[CmdletBinding()]
param(
    # The approved upscaled texture pack (tools\hdtextures; gitignored).
    [Parameter(Mandatory)][string]$Pack,
    # The 'Mech skins' normal maps (tools\hdtextures\skin_normals.py; gitignored).
    [Parameter(Mandatory)][string]$Normals,
    # Where the objects and the fragment go (next to the installer).
    [string]$OutDir = (Join-Path (Split-Path -Parent $PSScriptRoot) 'dist')
)

# Stages the release's texture objects (issue #69, owner decision
# 2026-12-12: one object per file, named by the file's SHA-256):
#   dist\textures\<sha256>                       the objects (the offline
#                                                mirror; Publish-Mw4Release.ps1
#                                                copies them to the host)
#   dist\manifest-textures.ini                   the fragment New-Mw4Release.ps1
#                                                merges into mw4patch-manifest.ini
# Unchanged content keeps its object, so re-running this after a small texture
# change compresses only what changed. Needs dist\mw4patch.exe of the same code
# (built by src\patcher\build.ps1 or tools\New-Mw4Release.ps1).
$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
$exe = Join-Path $repo 'dist\mw4patch.exe'
if (-not (Test-Path -LiteralPath $exe)) { throw "Missing $exe (build src\patcher first)" }
foreach ($d in $Pack, $Normals) {
    if (-not (Test-Path -LiteralPath $d -PathType Container)) { throw "Not a folder: $d" }
}

$list = Join-Path $repo 'artifacts\textures\bundle-list.txt'
New-Item -ItemType Directory -Force -Path (Split-Path -Parent $list) | Out-Null
python -I (Join-Path $repo 'tools\hdtextures\bundle_list.py') --pack $Pack --normals $Normals --out $list
if ($LASTEXITCODE) { throw 'bundle_list.py failed.' }

& $exe texfiles $list $OutDir
if ($LASTEXITCODE) { throw 'mw4patch.exe texfiles failed.' }

Write-Host "Objects in $(Join-Path $OutDir 'textures'); fragment at $(Join-Path $OutDir 'manifest-textures.ini')."
Write-Host 'Re-run tools\New-Mw4Release.ps1 to merge the fragment into the manifest.'
