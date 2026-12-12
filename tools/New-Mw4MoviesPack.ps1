[CmdletBinding()]
param(
    # The upscaled movies (<name>.mp4, issue #52; gitignored, made with
    # tools\hdmovies, docs\HOOK.md).
    [Parameter(Mandatory)][string]$Folder,
    # The pack version names the CONTENT, not the patch: it is part of the
    # file name, so unchanged movies keep the same name and the same URL on
    # the host, and a minor patch never re-uploads them (owner decision
    # 2026-12-11). Dated, e.g. 2026.12; default: the current month.
    [string]$PackVersion = (Get-Date -Format 'yyyy.MM'),
    # Where the pack goes (next to the installer).
    [string]$OutDir = (Join-Path (Split-Path -Parent $PSScriptRoot) 'dist')
)

# Builds the release's movies pack (issue #52; owner decision 2026-12-11):
#   dist\MW4Mercs-ModernizationPatch-Movies-<pack version>.mw4mov
# The installer installs it when it is next to the Setup exe or downloads it
# from the release host (src\patcher\main.cpp, "The movies pack"). The pack
# id changes only when a movie's content does. Needs dist\mw4patch.exe of the
# same code (built by src\patcher\build.ps1 or tools\New-Mw4Release.ps1).
$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
$exe = Join-Path $repo 'dist\mw4patch.exe'
if (-not (Test-Path -LiteralPath $exe)) { throw "Missing $exe (build src\patcher first)" }
if (-not (Test-Path -LiteralPath $Folder -PathType Container)) { throw "Not a folder: $Folder" }
if ($PackVersion -notmatch '^[A-Za-z0-9._-]+$') { throw "Bad pack version: $PackVersion" }

& $exe moviespack $Folder $OutDir $PackVersion
if ($LASTEXITCODE) { throw 'mw4patch.exe moviespack failed.' }

Get-ChildItem -LiteralPath $OutDir -Filter "MW4Mercs-ModernizationPatch-Movies-$PackVersion.mw4mov" | ForEach-Object {
    Write-Host ('{0}  {1:N0} MB  {2}' -f (Get-FileHash -LiteralPath $_.FullName -Algorithm SHA256).Hash.ToLowerInvariant(), ($_.Length / 1MB), $_.Name)
}
Write-Host "Pack version $PackVersion. Re-run tools\New-Mw4Release.ps1 to refresh the manifest."
