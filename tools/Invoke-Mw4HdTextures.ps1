<#
.SYNOPSIS
Development-only: runs the game on the Direct3D 11 backend with the upscaled
texture pack (issue #69) and captures the same frames with the upscaled and
the original textures.

.DESCRIPTION
The game is started with [debug] automation=1 and driven in-process
(Send-Mw4Automation.ps1; the real cursor, focus and desktop are never
touched): Main Menu, Instant Action, its MechLab (once as it is, once with
the 2-Ops - Gold camouflage, which the game paints at run time; saved for
the mission, the variant file is put back afterwards), then LAUNCH into the
mission. At the MechLab and in the mission the textures are switched
(through the automation request file, as the Ctrl+F11 hotkey would) and a
capture is taken each way: <name>-hd.png and <name>-orig.png.

-MadCat (2026-12-04, the owner's test case) skips the MechLab and plays
Instant Action's default map, Eaton - Merc Alley, in a Stock Mad Cat (picked
from the 'Mech list), in the outside view (V): the painted skin, the shadow,
the desert terrain, trees and sky. RESOURCE\Pilots (the player's saves) is
backed up and put back.

-Pack names the pack folder (tools/hdtextures/build.py finish); without it
the run only collects data. -Dump sets [debug] tex_dump=1: textures the pack
does not have are written to <install>\mw4hook-texdump\ and moved to the
output folder, to check the lookup keys.

Output: artifacts\hdtextures\<time>\ (captures, logs, dumps). With
-DeployBuild the freshly built artifacts\hook\ddraw.dll and dinput.dll are
used for the run and the installed ones are put back. mw4hook.ini is always
restored and the game is never left running.
#>
[CmdletBinding()]
param(
    [string]$Install = (Join-Path (Split-Path -Parent $PSScriptRoot) 'MekTek\Mechwarrior Mercenaries - Mektek Mekpak'),
    [string]$Pack = '',
    [switch]$Dump,
    [switch]$DeployBuild,
    [switch]$MadCat,
    [double]$TerrainLodBias = 0,
    [int]$MissionSeconds = 25,
    # -StopAtInstantAction: capture the Instant Action screen (ia-screen.png)
    # and stop (to find its controls). -IaCommands: automation commands run
    # on the Instant Action screen before LAUNCH (to choose the mission;
    # captured as ia-chosen.png).
    [switch]$StopAtInstantAction,
    # -Antialias N: [graphics] antialias=N (issue #71; with the enhanced look,
    # so the -hd captures have it and the -orig ones do not).
    [int]$Antialias = 0,
    [string[]]$IaCommands = @()
)

$ErrorActionPreference = 'Stop'
# The run stops every MW4Mercs process when it ends: never start while the
# player has the game open (2026-12-04: a run closed the owner's game).
if (Get-Process MW4Mercs -ErrorAction SilentlyContinue) {
    throw 'MW4Mercs is running: close the game first (this run would stop it).'
}
$repo = Split-Path -Parent $PSScriptRoot
$install = [IO.Path]::GetFullPath($Install)
$OutDir = Join-Path $repo ("artifacts\hdtextures\" + (Get-Date -Format 'yyyyMMdd-HHmmss'))
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
Add-Type -AssemblyName System.Drawing

$ini = Join-Path $install 'mw4hook.ini'
if (-not (Test-Path -LiteralPath $ini)) { throw "mw4hook.ini not found in $install (install the patch first)" }
$iniBackup = Join-Path $OutDir 'mw4hook.ini.orig'
Copy-Item -LiteralPath $ini -Destination $iniBackup -Force

$script:gamePid = 0
$script:logPath = ''
$script:ddrawLog = ''

function Write-Step([string]$Text) { Write-Output ("[{0:HH:mm:ss}] {1}" -f (Get-Date), $Text) }
function Get-GameProcesses { @(Get-Process MW4Mercs -ErrorAction SilentlyContinue) }
function Stop-Game {
    foreach ($round in 1..3) {
        $p = Get-GameProcesses
        if (-not $p) { if ($round -gt 1) { break }; Start-Sleep -Seconds 1; continue }
        $p | Stop-Process -Force -ErrorAction SilentlyContinue
        Start-Sleep -Seconds 4
    }
}
function Read-LogFile([string]$Path) {
    if (-not $Path -or -not (Test-Path -LiteralPath $Path)) { return @() }
    $stream = [IO.File]::Open($Path, 'Open', 'Read', 'ReadWrite')
    # Without the empty element after the last newline: a mark taken now must
    # not skip the next line written.
    try { return @(([IO.StreamReader]::new($stream).ReadToEnd() -replace '\r?\n$', '') -split "`r?`n") } finally { $stream.Dispose() }
}
function Get-LogMark { @(Read-LogFile $script:logPath).Count }
function Wait-Log([string]$Pattern, [int]$Mark, [double]$TimeoutSeconds = 20, [switch]$NoThrow, [string]$Path = '') {
    if (-not $Path) { $Path = $script:logPath }
    $deadline = (Get-Date).AddSeconds($TimeoutSeconds)
    do {
        if (-not (Get-Process -Id $script:gamePid -ErrorAction SilentlyContinue)) { throw "GAME: exited (pid $script:gamePid)" }
        $all = Read-LogFile $Path
        if ($Mark -lt $all.Count) {
            $hit = $all[$Mark..($all.Count - 1)] | Where-Object { $_ -match $Pattern } | Select-Object -First 1
            if ($hit) { return $hit }
        }
        Start-Sleep -Milliseconds 250
    } while ((Get-Date) -lt $deadline)
    if ($NoThrow) { return $null }
    throw "no log line /$Pattern/ within $TimeoutSeconds s"
}
function Send-Game([string[]]$Commands, [int]$TimeoutSeconds = 300) {
    & (Join-Path $PSScriptRoot 'Send-Mw4Automation.ps1') -Install $install -Command $Commands -ShotDir $OutDir `
        -TimeoutSeconds $TimeoutSeconds 2>&1 | Out-Null
}
function Save-Shot([string]$Name) {
    $file = "$Name.bmp"
    Send-Game @("shot $file")
    $bmp = Join-Path $install $file
    $png = Join-Path $OutDir "$Name.png"
    for ($i = 0; $i -lt 40 -and -not (Test-Path -LiteralPath $png); $i++) {
        Start-Sleep -Milliseconds 250
        if (Test-Path -LiteralPath $bmp) {
            Start-Sleep -Milliseconds 300
            $image = [System.Drawing.Image]::FromFile($bmp)
            $image.Save($png, [System.Drawing.Imaging.ImageFormat]::Png)
            $image.Dispose()
            Remove-Item -LiteralPath $bmp -Force
        }
    }
    if (-not (Test-Path -LiteralPath $png)) { Write-Step "  no capture: $Name" }
}
# Captures <name>-hd and <name>-orig (switching through the request file).
function Save-Pair([string]$Name) {
    if (-not $Pack) { Save-Shot $Name; return }
    $mark = @(Read-LogFile $script:ddrawLog).Count
    Save-Shot "$Name-hd"
    New-Item -ItemType File -Force -Path (Join-Path $install 'mw4hook-hdtex.req') | Out-Null
    Wait-Log 'hdtex: original textures' $mark 10 -Path $script:ddrawLog | Out-Null
    Start-Sleep -Milliseconds 3000  # past the switch badge
    Save-Shot "$Name-orig"
    $mark = @(Read-LogFile $script:ddrawLog).Count
    New-Item -ItemType File -Force -Path (Join-Path $install 'mw4hook-hdtex.req') | Out-Null
    Wait-Log 'hdtex: upscaled textures' $mark 10 -Path $script:ddrawLog | Out-Null
    Start-Sleep -Milliseconds 3000
}
function Click([int[]]$P) { @("smove $($P[0]) $($P[1])", 'wait 600', 'click', 'wait 400') }
function Invoke-Ui([string]$Name, [string[]]$Commands, [string]$Expect, [double]$TimeoutSeconds = 12, [int]$Tries = 5) {
    $prime = @('smove 400 12', 'wait 400', 'click', 'wait 400')  # the shell ignores a screen's first click
    for ($try = 1; $try -le $Tries; $try++) {
        $mark = Get-LogMark
        Send-Game ($prime + $Commands)
        if (Wait-Log $Expect $mark $TimeoutSeconds -NoThrow) { return }
        Write-Step "  $Name : no /$Expect/ (try $try of $Tries)"
        Start-Sleep -Seconds 2
    }
    throw "UI step '$Name' did not reach /$Expect/"
}

# Menu coordinates of the 800x600 shell (as tools/Test-Mw4Regression.ps1).
$ui = @{
    MainInstantAction = 387, 243; RosterStart = 678, 561
    IaLaunch = 385, 341; IaMechLab = 680, 548; IaLabClose = 712, 578; IaLabNeutral = 400, 12
    LabCamo = 298, 226; LabCamoGold = 200, 274; LabSave = 712, 554
    IaMech = 174, 108; IaListDown = 174, 244; IaListUp = 174, 125; IaListTop = 95, 126
}
# The Instant Action 'Mech the run saves with a camouflage.
$variant = Join-Path $install 'RESOURCE\VariantsMTMP3\-Elemental Variant1.mw4'
$variantBackup = Join-Path $OutDir 'Elemental Variant1.mw4.orig'
if (Test-Path -LiteralPath $variant) { Copy-Item -LiteralPath $variant -Destination $variantBackup -Force }

# The player's pilots (Instant Action keeps its 'Mech choice there).
$pilots = Join-Path $install 'RESOURCE\Pilots'
$pilotsBackup = Join-Path $OutDir 'Pilots.orig'
Copy-Item -LiteralPath $pilots -Destination $pilotsBackup -Recurse -Force

$deployed = @()
try {
    if ($DeployBuild) {
        foreach ($dll in 'ddraw.dll', 'dinput.dll') {
            $target = Join-Path $install $dll
            Copy-Item -LiteralPath $target -Destination (Join-Path $OutDir "$dll.installed") -Force
            Copy-Item -LiteralPath (Join-Path $repo "artifacts\hook\$dll") -Destination $target -Force
            $deployed += $dll
        }
    }
    $text = Get-Content -LiteralPath $iniBackup -Raw
    foreach ($section in 'debug', 'graphics') {
        $text = [regex]::Replace($text, "(?ms)\r?\n*^\[$section\]\r?\n(?:(?!^\[).)*", "`r`n")
    }
    $graphics = "[graphics]`r`nbackend=d3d11`r`n"
    if ($Pack) { $graphics += "hd_textures=1`r`nhd_textures_dir=$([IO.Path]::GetFullPath($Pack))`r`n" }
    if ($TerrainLodBias) { $graphics += "hd_terrain_lod_bias=$TerrainLodBias`r`n" }
    if ($Antialias) { $graphics += "antialias=$Antialias`r`n" }
    $debug = "[debug]`r`nautomation=1`r`n"
    if ($Dump) { $debug += "tex_dump=1`r`n" }
    Set-Content -LiteralPath $ini -Value ($text.TrimEnd() + "`r`n`r`n$graphics`r`n$debug") -NoNewline
    $dumpDir = Join-Path $install 'mw4hook-texdump'
    if (Test-Path -LiteralPath $dumpDir) { Remove-Item -LiteralPath $dumpDir -Recurse -Force }
    & (Join-Path $PSScriptRoot 'Set-Mw4IntroSkip.ps1') -Install $install | Out-Null

    Stop-Game
    Start-Process -FilePath (Join-Path $install 'MechWarrior 4 Mercenaries (Windowed).lnk') | Out-Null
    $deadline = (Get-Date).AddSeconds(90)
    while ((Get-Date) -lt $deadline -and -not $script:gamePid) {
        Start-Sleep -Milliseconds 500
        foreach ($p in Get-GameProcesses) {
            $log = Join-Path $install "mw4hook-logs\mw4hook-$($p.Id).log"
            if ((Test-Path -LiteralPath $log) -and (Select-String -LiteralPath $log -Pattern 'auto: automation enabled' -Quiet)) {
                $script:gamePid = $p.Id
                $script:logPath = $log
                $script:ddrawLog = Join-Path $install "mw4hook-logs\mw4hook-ddraw-$($p.Id).log"
            }
        }
    }
    if (-not $script:gamePid) { throw 'GAME: did not start' }
    Write-Step "game pid $script:gamePid"
    $hit = Wait-Log 'script: load (MainMenu|PilotEntry)\.script' 0 120
    if ($hit -match 'PilotEntry') {
        Start-Sleep -Seconds 3
        Invoke-Ui 'Roster START' (@('activate') + (Click $ui.RosterStart)) 'script: load MainMenu\.script' 15
    }
    Start-Sleep -Seconds 3
    Send-Game @('activate')

    Write-Step 'Instant Action'
    Invoke-Ui 'Main Menu > Instant Action' (Click $ui.MainInstantAction) '^shell: 1 ->' 20
    Start-Sleep -Seconds 3
    if ($IaCommands.Count) {
        Write-Step 'Instant Action: choosing the mission'
        Send-Game $IaCommands
        Start-Sleep -Seconds 2
        Save-Shot 'ia-chosen'
    }
    if ($StopAtInstantAction) {
        Send-Game @('smove 790 595', 'wait 500')
        Save-Shot 'ia-screen'
        Write-Step 'stopped at Instant Action'
        return
    }
    if ($MadCat) {
        # The player's 'Mech list: scrolled with its down arrow (75 rows),
        # back up 5: 'Mad Cat' is then the top row.
        Write-Step 'Mad Cat'
        $c = @("smove $($ui.IaMech[0]) $($ui.IaMech[1])", 'wait 600', 'click', 'wait 1500',
               "smove $($ui.IaListDown[0]) $($ui.IaListDown[1])", 'wait 300')
        foreach ($i in 1..75) { $c += 'click'; $c += 'wait 120' }
        $c += @("smove $($ui.IaListUp[0]) $($ui.IaListUp[1])", 'wait 300')
        foreach ($i in 1..5) { $c += 'click'; $c += 'wait 150' }
        $c += @("smove $($ui.IaListTop[0]) $($ui.IaListTop[1])", 'wait 400', 'click', 'wait 2500')
        Send-Game $c
        Save-Shot 'ia-madcat'
    } else {
    Write-Step 'MechLab'
    Invoke-Ui 'Instant Action > MechLab' (Click $ui.IaMechLab) 'script: load MechBay\.script' 30
    Start-Sleep -Seconds 6
    Send-Game @('smove 790 595')
    Save-Pair 'mechlab'
    # A camouflage the game paints at run time (2-Ops - Gold, the third row
    # of the list), saved so the mission uses it; the variant file is put
    # back afterwards.
    Write-Step 'MechLab camouflage'
    Send-Game @("smove $($ui.LabCamo[0]) $($ui.LabCamo[1])", 'wait 600', 'click', 'wait 1200')
    Send-Game @("smove $($ui.LabCamoGold[0]) $($ui.LabCamoGold[1])", 'wait 600', 'click', 'wait 4000')
    Send-Game @('smove 790 595')
    Save-Pair 'mechlab-camo'
    Send-Game @("smove $($ui.LabSave[0]) $($ui.LabSave[1])", 'wait 600', 'click', 'wait 2500')
    Invoke-Ui 'MechLab > Close' ((Click $ui.IaLabNeutral) + (Click $ui.IaLabClose)) '^shell: 1 ->' 30
    Start-Sleep -Seconds 2
    }

    Write-Step 'LAUNCH'
    $mark = Get-LogMark
    Invoke-Ui 'Instant Action > LAUNCH' (Click $ui.IaLaunch) 'script: load Loading\.script' 20 3
    Wait-Log '^gos_SetScreenMode \d+x\d+ -> (?!800x600)\d+x\d+x\d+' $mark 180 | Out-Null
    Start-Sleep -Seconds 12
    Send-Game @('activate')
    Write-Step 'mission'
    if ($MadCat) {
        Save-Pair 'mission-cockpit'
        Send-Game @('key 86 100', 'wait 2500')  # V: the outside view
    }
    Save-Pair 'mission-start'
    Send-Game @('key 65 1200', 'wait 1500')  # turn left a little
    Save-Pair 'mission-turned'
    Send-Game @('key 87 2500', 'wait 2000', 'key 88 100', 'wait 1500')  # walk forward, stop
    Save-Pair 'mission-walked'
    Start-Sleep -Seconds $MissionSeconds
    Write-Step 'done'
}
finally {
    $logs = Get-ChildItem -LiteralPath (Join-Path $install "mw4hook-logs") -File -ErrorAction SilentlyContinue | Where-Object { $_.Name -match "^mw4hook-(ddraw-)?$($script:gamePid)\.log$" }
    Stop-Game
    foreach ($f in $logs) { Copy-Item -LiteralPath $f.FullName -Destination (Join-Path $OutDir $f.Name) -Force }
    $dumpDir = Join-Path $install 'mw4hook-texdump'
    if (Test-Path -LiteralPath $dumpDir) { Move-Item -LiteralPath $dumpDir -Destination (Join-Path $OutDir 'texdump') -Force }
    Remove-Item -LiteralPath (Join-Path $install 'mw4hook-hdtex.req') -Force -ErrorAction SilentlyContinue
    Copy-Item -LiteralPath $iniBackup -Destination $ini -Force
    if (Test-Path -LiteralPath $variantBackup) { Copy-Item -LiteralPath $variantBackup -Destination $variant -Force }
    if (Test-Path -LiteralPath $pilotsBackup) {
        Remove-Item -LiteralPath $pilots -Recurse -Force
        Copy-Item -LiteralPath $pilotsBackup -Destination $pilots -Recurse -Force
    }
    & (Join-Path $PSScriptRoot 'Set-Mw4IntroSkip.ps1') -Install $install -Restore | Out-Null
    foreach ($dll in $deployed) {
        Copy-Item -LiteralPath (Join-Path $OutDir "$dll.installed") -Destination (Join-Path $install $dll) -Force
    }
    Write-Output "Output: $OutDir"
}
