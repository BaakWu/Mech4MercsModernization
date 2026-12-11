[CmdletBinding()]
param(
    # The approved upscaled texture pack (tools\hdtextures; gitignored).
    [Parameter(Mandatory)][string]$Pack,
    # The 'Mech skins' normal maps (tools\hdtextures\skin_normals.py; gitignored).
    [Parameter(Mandatory)][string]$Normals,
    # Where the bundles go (next to the installer).
    [string]$OutDir = (Join-Path (Split-Path -Parent $PSScriptRoot) 'dist')
)

# Builds the release's texture bundles (issue #69, owner decision 2026-12-11):
#   dist\MW4Mercs-ModernizationPatch-Textures-<version>-<k>of<n>.mw4tex
# Each is under 2 GB (GitHub's limit for a release file). The installer
# installs them when they are next to it (src\patcher\main.cpp, "Upscaled
# texture bundles"). Needs dist\mw4patch.exe of the same version (built by
# src\patcher\build.ps1 or tools\New-Mw4Release.ps1).
$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
$exe = Join-Path $repo 'dist\mw4patch.exe'
if (-not (Test-Path -LiteralPath $exe)) { throw "Missing $exe (build src\patcher first)" }
foreach ($d in $Pack, $Normals) {
    if (-not (Test-Path -LiteralPath $d -PathType Container)) { throw "Not a folder: $d" }
}

$list = Join-Path $repo 'artifacts\textures\bundle-list.txt'
python -I (Join-Path $repo 'tools\hdtextures\bundle_list.py') --pack $Pack --normals $Normals --out $list
if ($LASTEXITCODE) { throw 'bundle_list.py failed.' }

& $exe bundle $list $OutDir
if ($LASTEXITCODE) { throw 'mw4patch.exe bundle failed.' }

Get-ChildItem -LiteralPath $OutDir -Filter 'MW4Mercs-ModernizationPatch-Textures-*.mw4tex' | Sort-Object Name | ForEach-Object {
    Write-Host ('{0}  {1:N0} MB  {2}' -f (Get-FileHash -LiteralPath $_.FullName -Algorithm SHA256).Hash.ToLowerInvariant(), ($_.Length / 1MB), $_.Name)
}
