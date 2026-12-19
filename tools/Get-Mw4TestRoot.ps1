# Both the reset and regression scripts must use the same extraction root.
# Some local copies were extracted with an extra MekTek directory.
param([string]$Root = (Join-Path (Split-Path -Parent $PSScriptRoot) 'MekTek'))

$game = 'Mechwarrior Mercenaries - Mektek Mekpak'
$nested = Join-Path $Root 'MekTek'
if (Test-Path -LiteralPath (Join-Path $nested $game) -PathType Container) {
    if (Test-Path -LiteralPath (Join-Path $Root $game)) {
        throw "Two game folders under $Root. Refusing to reset either roster."
    }
    return $nested
}
return $Root
