[CmdletBinding()]
param(
    # The installer to append the pack to (the GUI release build).
    [Parameter(Mandatory = $true)][string]$Installer,
    [string]$Engine = '',
    [string]$Maps = '',
    [string]$Movies = '',
    [string]$VersionDll = ''
)

# Appends the Reforged pack (issue #64) to the installer: MW4Engine (the
# DirectX 11 renderer by DIMOSUS.X) with our version.dll in place of its own,
# the upscaled movies in MPEG-1 for it (tools/hdmovies/reforged.py) and the
# HD Map Pack (Cyber Lord). The owner confirmed both mods may be
# redistributed (2026-12-01). Layout read by src/patcher/main.cpp
# (ReforgedPack): the files' bytes, then UTF-8 lines
# "<offset>\t<size>\t<sha256>\t<relative path>", then a 24-byte footer
# "MW4RFGD1" + directory offset + directory size (uint64, little-endian).
# Every path must be new to the game folder: a path in the full 3.1c
# manifest stops the build.
$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
if (-not $Engine) { $Engine = Get-ChildItem (Join-Path $repo 'DX11HDFeatures') -Filter 'MW4Engine_*.zip' | Sort-Object Name | Select-Object -Last 1 -ExpandProperty FullName }
if (-not $Maps) { $Maps = Join-Path $repo 'DX11HDFeatures\HDMapPack.zip' }
if (-not $Movies) { $Movies = Join-Path $repo 'hd-movies-reforged' }
if (-not $VersionDll) { $VersionDll = Join-Path $repo 'artifacts\hook\version.dll' }
foreach ($p in $Installer, $Engine, $Maps, $VersionDll) {
    if (-not (Test-Path -LiteralPath $p -PathType Leaf)) { throw "Not found: $p" }
}
if (-not (Test-Path -LiteralPath $Movies -PathType Container)) { throw "Not found: $Movies (run tools\hdmovies\reforged.py)" }

$stage = Join-Path $repo 'artifacts\reforged-stage'
if (Test-Path -LiteralPath $stage) { Remove-Item -LiteralPath $stage -Recurse -Force }
New-Item -ItemType Directory -Path $stage | Out-Null
Add-Type -AssemblyName System.IO.Compression.FileSystem
[IO.Compression.ZipFile]::ExtractToDirectory($Engine, $stage)
Copy-Item -LiteralPath $VersionDll -Destination (Join-Path $stage 'version.dll') -Force   # ours: the switch
$movieDir = Join-Path $stage 'mw4patch-reforged\movies'
$mapDir = Join-Path $stage 'mw4patch-reforged\maps'
New-Item -ItemType Directory -Path $movieDir, $mapDir -Force | Out-Null
Copy-Item -Path (Join-Path $Movies '*') -Destination $movieDir
$mapStage = Join-Path $stage '_maps'
[IO.Compression.ZipFile]::ExtractToDirectory($Maps, $mapStage)
Get-ChildItem -LiteralPath $mapStage -Filter '*.mw4' | Copy-Item -Destination $mapDir
$readme = Get-ChildItem -LiteralPath $mapStage -Filter 'Readme.txt' | Select-Object -First 1
if ($readme) { Copy-Item -LiteralPath $readme.FullName -Destination (Join-Path $mapDir 'HD-Map-Pack-Readme.txt') }
Remove-Item -LiteralPath $mapStage -Recurse -Force

$files = @(Get-ChildItem -LiteralPath $stage -Recurse -File | Sort-Object FullName)
$stock = @{}
foreach ($line in Get-Content (Join-Path $repo 'manifests\mw4-mercs-3.1c-full.sha256')) {
    if ($line -match '^\S+ \*(.+)$') { $stock[($Matches[1] -replace '/', '\').ToLowerInvariant()] = $true }
}
$entries = foreach ($f in $files) {
    $rel = $f.FullName.Substring($stage.Length + 1)
    if ($stock.ContainsKey($rel.ToLowerInvariant())) { throw "The pack would overwrite a game file: $rel" }
    [pscustomobject]@{ Path = $rel; File = $f }
}

$out = [IO.File]::Open($Installer, [IO.FileMode]::Append, [IO.FileAccess]::Write)
try {
    $dir = New-Object System.Text.StringBuilder
    $total = 0L
    foreach ($e in $entries) {
        $offset = $out.Position
        $in = [IO.File]::OpenRead($e.File.FullName)
        try { $in.CopyTo($out, 4MB) } finally { $in.Dispose() }
        $hash = (Get-FileHash -LiteralPath $e.File.FullName -Algorithm SHA256).Hash.ToLowerInvariant()
        [void]$dir.Append("$offset`t$($e.File.Length)`t$hash`t$($e.Path)`n")
        $total += $e.File.Length
    }
    $dirBytes = [Text.Encoding]::UTF8.GetBytes($dir.ToString())
    $dirOffset = $out.Position
    $out.Write($dirBytes, 0, $dirBytes.Length)
    $footer = New-Object byte[] 24
    [Text.Encoding]::ASCII.GetBytes('MW4RFGD1').CopyTo($footer, 0)
    [BitConverter]::GetBytes([UInt64]$dirOffset).CopyTo($footer, 8)
    [BitConverter]::GetBytes([UInt64]$dirBytes.Length).CopyTo($footer, 16)
    $out.Write($footer, 0, 24)
} finally {
    $out.Dispose()
}
Remove-Item -LiteralPath $stage -Recurse -Force
Write-Output ("Reforged pack: {0} files, {1:N0} MB appended to {2}" -f $entries.Count, ($total / 1MB), $Installer)
