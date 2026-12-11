[CmdletBinding()]
param(
    # Release version (default: kToolVersion in src\patcher\main.cpp).
    [string]$Version = ''
)

# One download with everything, for sites like ModDB:
#   dist\MW4Mercs-ModernizationPatch-<version>-Full.zip
# holding a MW4Mercs-ModernizationPatch-<version>\ folder with the Setup exe,
# every texture bundle and HOW-TO-INSTALL.txt. The exe and bundles are
# already compressed, so they are stored as they are (Zip64; Windows'
# Extract All opens it).
$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
$dist = Join-Path $repo 'dist'
if (-not $Version) {
    $main = Get-Content (Join-Path $repo 'src\patcher\main.cpp') -Raw
    if ($main -notmatch 'kToolVersion\s*=\s*L"([^"]+)"') { throw 'kToolVersion not found' }
    $Version = $Matches[1]
}
$setup = Join-Path $dist "MW4Mercs-ModernizationPatch-Setup-$Version.exe"
if (-not (Test-Path -LiteralPath $setup)) { throw "Missing $setup (tools\New-Mw4Release.ps1)" }
$bundles = @(Get-ChildItem -LiteralPath $dist -Filter "MW4Mercs-ModernizationPatch-Textures-$Version-*.mw4tex" | Sort-Object Name)
if (-not $bundles) { throw "No texture bundles for $Version in $dist" }
if ($bundles[0].Name -notmatch '-1of(\d+)\.mw4tex$' -or $bundles.Count -ne [int]$Matches[1]) {
    throw "Expected every texture bundle part, found: $($bundles.Name -join ', ')"
}

$folder = "MW4Mercs-ModernizationPatch-$Version"
$howTo = @"
MechWarrior 4 Mercenaries Modernization Patch $Version
For MechWarrior 4: Mercenaries 3.1c (MekTek, 51.03.01.0030)

1. Extract this zip. Keep all files of this folder together:
   MW4Mercs-ModernizationPatch-Setup-$Version.exe and the $($bundles.Count) .mw4tex texture files.
2. Run MW4Mercs-ModernizationPatch-Setup-$Version.exe.
3. Check that it found your game folder (or use Browse), tick the options
   you want and click Install. "Upscaled textures" is ticked when all
   $($bundles.Count) .mw4tex files are next to the Setup exe. Installing them takes a few
   minutes and about 11 GB of disk space.
4. Click Play.

In a mission, Ctrl+F10 switches the new look (lighting and upscaled
textures) off and back on.

Run the Setup exe again to change options, update, or Uninstall (which puts
back everything the patch changed). After installing, this folder can be
deleted.

Source, documentation and issues:
https://github.com/BaakWu/Mech4MercsModernization
"@

$zip = Join-Path $dist "$folder-Full.zip"
Remove-Item -LiteralPath $zip -ErrorAction SilentlyContinue
Add-Type -AssemblyName System.IO.Compression
$stream = [IO.File]::Open($zip, [IO.FileMode]::CreateNew)
$archive = [IO.Compression.ZipArchive]::new($stream, [IO.Compression.ZipArchiveMode]::Create)
try {
    $entry = $archive.CreateEntry("$folder/HOW-TO-INSTALL.txt", [IO.Compression.CompressionLevel]::Optimal)
    $w = [IO.StreamWriter]::new($entry.Open(), [Text.UTF8Encoding]::new($false))
    $w.Write(($howTo -replace "`r?`n", "`r`n")); $w.Dispose()
    foreach ($f in @(Get-Item -LiteralPath $setup) + $bundles) {
        Write-Host "adding $($f.Name) ($([math]::Round($f.Length / 1MB)) MB)"
        $entry = $archive.CreateEntry("$folder/$($f.Name)", [IO.Compression.CompressionLevel]::NoCompression)
        $entry.LastWriteTime = $f.LastWriteTime
        $out = $entry.Open(); $in = [IO.File]::OpenRead($f.FullName)
        try { $in.CopyTo($out, 4MB) } finally { $in.Dispose(); $out.Dispose() }
    }
} finally {
    $archive.Dispose(); $stream.Dispose()
}

# Check: every file in the zip is byte-identical to its source.
$check = [IO.Compression.ZipFile]::OpenRead($zip)
try {
    foreach ($f in @(Get-Item -LiteralPath $setup) + $bundles) {
        $e = $check.GetEntry("$folder/$($f.Name)")
        if (-not $e -or $e.Length -ne $f.Length) { throw "zip entry wrong: $($f.Name)" }
        $s = $e.Open()
        try { $h = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($s)).ToLowerInvariant() } finally { $s.Dispose() }
        if ($h -ne (Get-FileHash -LiteralPath $f.FullName -Algorithm SHA256).Hash.ToLowerInvariant()) { throw "zip entry differs: $($f.Name)" }
    }
} finally { $check.Dispose() }

$item = Get-Item -LiteralPath $zip
Write-Host ("{0}  {1:N0} MB" -f $item.FullName, ($item.Length / 1MB))
Write-Host ("SHA-256: {0}" -f (Get-FileHash -LiteralPath $zip -Algorithm SHA256).Hash.ToLowerInvariant())
