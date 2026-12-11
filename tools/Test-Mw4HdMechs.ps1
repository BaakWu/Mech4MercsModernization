<#
.SYNOPSIS
Development-only (issue #84): checks that every 'Mech's upscaled skin is
recognised, in the MechLab for several camouflages and in a mission, and
captures side-by-side pairs of a set of 'Mechs for the owner.

.DESCRIPTION
The game is started with [debug] automation=1 and driven in-process (the
real cursor, focus and desktop are never touched). For every 'Mech of the
Instant Action list (selected through its 'Mech droplist: the list is
anchored with its up arrow, scrolled down to the row, the top row clicked),
the MechLab is opened and each camouflage of -CamoRows is applied: the
painted skin the game uploads for it must be recognised by the hook, which
logs 'hdtex: painted skin <base> + <camo>'. A camo with no line is a miss
and is reported. -AllCamos cycles every camouflage of the list on one
'Mech, so every camo code is seen against one base. -Mission plays Instant
Action's Eaton - Merc Alley in a Stock Mad Cat: the mission's own 'Mechs
exercise the small painted skins (128 px and below).

-Pilot names a folder under RESOURCE\Pilots (cvb, Bubblewhip): the other
pilots are moved out for the run (the whole folder is backed up and put
back), so the run's pilot is known. The pilots differ in the tone the game
uploads textures with (Bubblewhip is darker: the painted-skin lines show
an offset and the run logs a fitted tone).

-Dump sets [debug] tex_dump=1: textures the pack does not have are written
to <install>\mw4hook-texdump\ and moved to the output folder, and every
replaced texture logs a 'hit' line (ready-made skins name their file).

Output: artifacts\hdmechs\<time>\ (captures, logs, report.md). With
-DeployBuild the freshly built artifacts\hook\ddraw.dll and dinput.dll are
used for the run and the installed ones are put back. mw4hook.ini is always
restored and the game is never left running.

.PARAMETER Rows
Instant Action 'Mech list rows to check (1 = the first 'Mech; row 0 is the
list's blank entry; the list has 129 rows, logged by the game as
"shell: 114 row N 'name'"). Empty: every row, walked in order (the list
is anchored once, then one down-arrow click per 'Mech). A subset is
anchored per row. Note that `pwsh -File` mangles `-Rows 1,2` (it binds
12): pass `-RowsSpec "1,2"` or run through `-Command`.

.PARAMETER ShotMechs
Rows to capture as hd/orig pairs in the MechLab (with every recognised
camouflage of -CamoRows applied), for the owner's side-by-side review.

.EXAMPLE
pwsh tools\Test-Mw4HdMechs.ps1 -Pack hd-textures-play6 -Pilot cvb
pwsh tools\Test-Mw4HdMechs.ps1 -Pack hd-textures-play6 -Pilot Bubblewhip
pwsh -Command "& tools\Test-Mw4HdMechs.ps1 -Pack hd-textures-play6 -Pilot cvb -Rows 1,2,3 -ShotMechs 1,2,3"
#>
[CmdletBinding()]
param(
    [string]$Install = (Join-Path (Split-Path -Parent $PSScriptRoot) 'MekTek\Mechwarrior Mercenaries - Mektek Mekpak'),
    [string]$Pack = '',
    [string]$Pilot = '',
    [int[]]$CamoRows = @(0, 2, 7),
    [switch]$AllCamos,
    # -File mangles "-Rows 1,2" (it binds 12); pass a string or use -Command.
    [string]$RowsSpec = '',
    [int[]]$Rows = @(),
    [int]$MechCount = 129,
    [int[]]$ShotMechs = @(),
    [switch]$Mission,
    [switch]$Dump,
    [switch]$DeployBuild,
    [double]$MissionSeconds = 20
)

$ErrorActionPreference = 'Stop'
# The run stops every MW4Mercs process when it ends: never start while the
# player has the game open.
if (Get-Process MW4Mercs -ErrorAction SilentlyContinue) {
    throw 'MW4Mercs is running: close the game first (this run would stop it).'
}
$repo = Split-Path -Parent $PSScriptRoot
$install = [IO.Path]::GetFullPath($Install)
$OutDir = Join-Path $repo ("artifacts\hdmechs\" + (Get-Date -Format 'yyyyMMdd-HHmmss'))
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

# Menu coordinates of the 800x600 shell (as tools/Invoke-Mw4HdTextures.ps1
# and tools/Test-Mw4Regression.ps1). The droplist rows follow
# mercsshellscripts\listboxes.script: rows start below the closed label,
# one itemHeight apart ('Mech list: 16 px, 8 rows; camouflage: 20 px, 12).
$ui = @{
    MainInstantAction = 387, 243; RosterStart = 678, 561
    IaLaunch = 385, 341; IaMechLab = 680, 548; IaLabClose = 712, 578; IaLabNeutral = 400, 12
    LabCamo = 298, 226                     # the camouflage droplist, closed
    LabCamoRow0 = 200, 234                  # rows 20 px apart (2-Ops - Gold: row 2, y 274)
    LabCamoDown = 299, 466                  # the open list's down arrow (12 rows)
    IaMech = 174, 108                       # the 'Mech droplist, closed
    IaListUp = 174, 125; IaListDown = 174, 244
    IaListTop = 95, 126                     # the open list's top row
}

# Opens the Instant Action 'Mech droplist and selects row $Row (1 = the
# first 'Mech; row 0 is the list's blank entry). The list opens at the
# current selection, so the list is anchored at its top with the up arrow
# (extra clicks clamp), scrolled down to the row, the top row clicked.
# The selection is logged: "shell: <id> ->1 <n> '<name>'" (the main log).
function Select-MechRow([int]$Row) {
    $c = @("smove $($ui.IaMech[0]) $($ui.IaMech[1])", 'wait 500', 'click', 'wait 1200',
           "smove $($ui.IaListUp[0]) $($ui.IaListUp[1])", 'wait 300')
    foreach ($i in 1..100) { $c += 'click'; $c += 'wait 55' }
    if ($Row -gt 0) {
        $c += @("smove $($ui.IaListDown[0]) $($ui.IaListDown[1])", 'wait 300')
        foreach ($i in 1..$Row) { $c += 'click'; $c += 'wait 90' }
    }
    $c += @("smove $($ui.IaListTop[0]) $($ui.IaListTop[1])", 'wait 400', 'click', 'wait 2500')
    Send-Game $c
}

# The next 'Mech after the one selected (the list reopens at the selection,
# measured on the Eaton runs: one down arrow click, the top row). Used for
# consecutive rows of the sweep; the report shows the name of each row, so
# a step that did not advance is visible.
function Select-NextMech() {
    Send-Game @("smove $($ui.IaMech[0]) $($ui.IaMech[1])", 'wait 500', 'click', 'wait 1000',
                "smove $($ui.IaListDown[0]) $($ui.IaListDown[1])", 'wait 300', 'click', 'wait 400',
                "smove $($ui.IaListTop[0]) $($ui.IaListTop[1])", 'wait 400', 'click', 'wait 2500')
}

# Applies camouflage row $Row in the MechLab and returns the 'hdtex:' lines
# it produced ('painted skin' for a recognised mix, 'hit' with -Dump for a
# ready-made skin; empty = a miss).
function Invoke-CamoRow([int]$Row) {
    $c = @("smove $($ui.LabCamo[0]) $($ui.LabCamo[1])", 'wait 600', 'click', 'wait 1200')
    if ($Row -gt 11) {
        # Scroll the open list down (row 11 stays the last visible row).
        $c += @("smove $($ui.LabCamoDown[0]) $($ui.LabCamoDown[1])", 'wait 300')
        foreach ($k in 1..($Row - 11)) { $c += 'click'; $c += 'wait 110' }
    }
    $y = $ui.LabCamoRow0[1] + 20 * [Math]::Min($Row, 11)
    $mark = @(Read-LogFile $script:ddrawLog).Count
    Send-Game ($c + @("smove $($ui.LabCamoRow0[0]) $y", 'wait 600', 'click', 'wait 3500'))
    $all = @(Read-LogFile $script:ddrawLog)
    if ($mark -ge $all.Count) { return @() }
    return @($all[$mark..($all.Count - 1)] | Where-Object { $_ -match 'hdtex: (painted skin|hit)' })
}

# The player's pilots: the whole folder is backed up and put back; with
# -Pilot the others are moved out so the run's pilot is known.
$pilots = Join-Path $install 'RESOURCE\Pilots'
$pilotsBackup = Join-Path $OutDir 'Pilots.orig'
Copy-Item -LiteralPath $pilots -Destination $pilotsBackup -Recurse -Force

$deployed = @()
$sweep = @()          # per 'Mech row: ordered Row/Base/Hits/Misses
$allCamosRows = @()   # per camo row: ordered Row/Code
$missionLines = @()
try {
    if ($Pilot) {
        $keep = Join-Path $pilots $Pilot
        if (-not (Test-Path -LiteralPath $keep)) { throw "pilot '$Pilot' not found under $pilots" }
        Get-ChildItem -LiteralPath $pilots -Directory | Where-Object Name -ne $Pilot |
            ForEach-Object { Remove-Item -LiteralPath $_.FullName -Recurse -Force }
        Write-Step "pilot: $Pilot (the others moved out for the run)"
    }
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

    if ($RowsSpec) { $Rows = [int[]]($RowsSpec -split '[ ,]+' | Where-Object { $_ }) }
    $mechRows = if ($Rows.Count) { $Rows } else { 1..($MechCount - 1) }
    # The default walk runs the whole list in order: anchor once (the list
    # opens at the current selection, measured on the Eaton runs), then one
    # down arrow click per 'Mech. A subset re-anchors for every row.
    $consecutive = -not $Rows.Count
    for ($i = 1; $i -lt $mechRows.Count; $i++) {
        if ($mechRows[$i] -ne $mechRows[$i - 1] + 1) { $consecutive = $false }
    }
    Write-Step "MechLab: $($mechRows.Count) 'Mech rows, camo rows $($CamoRows -join ',')"
    foreach ($row in $mechRows) {
        $nameMark = Get-LogMark
        if ($consecutive) {
            if ($row -eq $mechRows[0]) { Select-MechRow $row } else { Select-NextMech }
        } else {
            Select-MechRow $row
        }
        # The selection logs the 'Mech's name ("shell: <id> ->1 <n> '<name>').
        $name = ''
        $all = @(Read-LogFile $script:logPath)
        if ($nameMark -lt $all.Count) {
            foreach ($l in $all[$nameMark..($all.Count - 1)]) {
                if ($l -match "shell: \d+ ->1 \d+ '([^']+)'") { $name = $Matches[1]; break }
            }
        }
        $entry = [ordered]@{ Row = $row; Name = $name; Base = ''; Hits = @(); Misses = @() }
        try {
            Invoke-Ui 'Instant Action > MechLab' (Click $ui.IaMechLab) 'script: load MechBay\.script' 30
            Start-Sleep -Seconds 6
            Send-Game @('smove 790 595')
            if ($ShotMechs -contains $row) { Save-Pair ("mech{0:d2}" -f $row) }
            foreach ($camo in $CamoRows) {
                $lines = Invoke-CamoRow $camo
                $skin = @($lines | Where-Object { $_ -match 'painted skin' })
                if ($skin) {
                    $entry.Hits += "camo row ${camo}: $($skin[0] -replace '^.*hdtex: ', '')"
                    if (-not $entry.Base -and $skin[0] -match '@a(\w+)\d*\.tga') { $entry.Base = $Matches[1] }
                    if ($ShotMechs -contains $row) { Save-Pair ("mech{0:d2}-camo{1}" -f $row, $camo) }
                } else {
                    $ready = @($lines | Where-Object { $_ -match 'hit ' })
                    if ($ready) {
                        $entry.Hits += "camo row ${camo} (ready-made): $($ready[0] -replace '^.*hdtex: ', '')"
                        if (-not $entry.Base) { $entry.Base = '(ready-made)' }
                    } else {
                        $entry.Misses += $camo
                    }
                }
            }
        } catch {
            Write-Step "  row ${row}: $($_.Exception.Message)"
            if (-not $entry.Misses.Count) { $entry.Misses = $CamoRows }
        }
        $sweep += $entry
        if ($consecutive -and $entry.Name -and $sweep.Count -gt 1 -and
            $sweep[$sweep.Count - 2].Name -eq $entry.Name) {
            Write-Step "  row ${row}: still '$($entry.Name)' - the walk did not advance; re-anchoring"
            Select-MechRow $row
        }
        try {
            Invoke-Ui 'MechLab > Close' ((Click $ui.IaLabNeutral) + (Click $ui.IaLabClose)) '^shell: 1 ->' 30
        } catch {
            Write-Step "  row ${row}: the MechLab would not close; stopping the sweep"
            break
        }
        Start-Sleep -Seconds 2
        if (($sweep.Count % 10) -eq 0) {
            $seen = @($sweep | Where-Object { $_.Base -and $_.Base -ne '(ready-made)' }).Count
            Write-Step ("  {0}/{1} rows, {2} painted 'Mechs recognised" -f $sweep.Count, $mechRows.Count, $seen)
        }
    }

    if ($AllCamos) {
        # Every camouflage on one 'Mech: the Mad Cat (its anchor is known
        # from tools/Invoke-Mw4HdTextures.ps1: 75 down, 5 up).
        Write-Step 'All camouflages on the Mad Cat'
        $c = @("smove $($ui.IaMech[0]) $($ui.IaMech[1])", 'wait 600', 'click', 'wait 1500',
               "smove $($ui.IaListDown[0]) $($ui.IaListDown[1])", 'wait 300')
        foreach ($i in 1..75) { $c += 'click'; $c += 'wait 120' }
        $c += @("smove $($ui.IaListUp[0]) $($ui.IaListUp[1])", 'wait 300')
        foreach ($i in 1..5) { $c += 'click'; $c += 'wait 150' }
        $c += @("smove $($ui.IaListTop[0]) $($ui.IaListTop[1])", 'wait 400', 'click', 'wait 2500')
        Send-Game $c
        Invoke-Ui 'Instant Action > MechLab' (Click $ui.IaMechLab) 'script: load MechBay\.script' 30
        Start-Sleep -Seconds 6
        for ($camo = 0; $camo -lt 48; $camo++) {
            $lines = Invoke-CamoRow $camo
            $code = ''
            $line = @($lines | Where-Object { $_ -match 'painted skin' }) | Select-Object -First 1
            if ($line -and $line -match 'skin(.)\d*\.tga') { $code = $Matches[1] }
            $allCamosRows += [ordered]@{ Row = $camo; Code = $code }
        }
        Invoke-Ui 'MechLab > Close' ((Click $ui.IaLabNeutral) + (Click $ui.IaLabClose)) '^shell: 1 ->' 30
        $codes = @($allCamosRows | Where-Object { $_.Code })
        Write-Step "camouflages recognised: $($codes.Count) of $($allCamosRows.Count) rows"
    }

    if ($Mission) {
        Write-Step 'Mission: Eaton - Merc Alley, Stock Mad Cat'
        $c = @("smove $($ui.IaMech[0]) $($ui.IaMech[1])", 'wait 600', 'click', 'wait 1500',
               "smove $($ui.IaListDown[0]) $($ui.IaListDown[1])", 'wait 300')
        foreach ($i in 1..75) { $c += 'click'; $c += 'wait 120' }
        $c += @("smove $($ui.IaListUp[0]) $($ui.IaListUp[1])", 'wait 300')
        foreach ($i in 1..5) { $c += 'click'; $c += 'wait 150' }
        $c += @("smove $($ui.IaListTop[0]) $($ui.IaListTop[1])", 'wait 400', 'click', 'wait 2500')
        Send-Game $c
        $mark = Get-LogMark
        Invoke-Ui 'Instant Action > LAUNCH' (Click $ui.IaLaunch) 'script: load Loading\.script' 20 3
        Wait-Log '^gos_SetScreenMode \d+x\d+ -> (?!800x600)\d+x\d+x\d+' $mark 180 | Out-Null
        Start-Sleep -Seconds 12
        Send-Game @('activate')
        Save-Pair 'mission-cockpit'
        Send-Game @('key 86 100', 'wait 2500')  # V: the outside view
        Save-Pair 'mission-start'
        Start-Sleep -Seconds $MissionSeconds
        $missionLines = @(Read-LogFile $script:ddrawLog) |
            Where-Object { $_ -match 'hdtex: painted skin' }
        Write-Step 'done'
    }
} finally {
    $logs = Get-ChildItem -LiteralPath (Join-Path $install "mw4hook-logs") -File -ErrorAction SilentlyContinue | Where-Object { $_.Name -match "^mw4hook-(ddraw-)?$($script:gamePid)\.log$" }
    Stop-Game
    foreach ($f in $logs) { Copy-Item -LiteralPath $f.FullName -Destination (Join-Path $OutDir $f.Name) -Force }
    $dumpDir = Join-Path $install 'mw4hook-texdump'
    if (Test-Path -LiteralPath $dumpDir) { Move-Item -LiteralPath $dumpDir -Destination (Join-Path $OutDir 'texdump') -Force }
    Remove-Item -LiteralPath (Join-Path $install 'mw4hook-hdtex.req') -Force -ErrorAction SilentlyContinue
    Copy-Item -LiteralPath $iniBackup -Destination $ini -Force
    if (Test-Path -LiteralPath $pilotsBackup) {
        Remove-Item -LiteralPath $pilots -Recurse -Force
        Copy-Item -LiteralPath $pilotsBackup -Destination $pilots -Recurse -Force
    }
    & (Join-Path $PSScriptRoot 'Set-Mw4IntroSkip.ps1') -Install $install -Restore | Out-Null
    foreach ($dll in $deployed) {
        Copy-Item -LiteralPath (Join-Path $OutDir "$dll.installed") -Destination (Join-Path $install $dll) -Force
    }

    # report.md: what was recognised, what was not.
    $dd = ''
    if ($script:ddrawLog) {
        $cand = Join-Path $OutDir (Split-Path $script:ddrawLog -Leaf)
        $dd = if (Test-Path -LiteralPath $cand) { $cand } else { $script:ddrawLog }
    }
    $tone = ''
    if ($dd -and (Test-Path -LiteralPath $dd)) {
        $tone = (Select-String -LiteralPath $dd -Pattern 'the game''s texture tone this session' |
            Select-Object -First 1).Line
    }
    $r = @()
    $r += "# HD 'Mech skins (issue #84): recognition check"
    $r += ""
    $r += "- pack: $(if ($Pack) {[IO.Path]::GetFullPath($Pack)} else {'none (data only)'})"
    $r += "- pilot: $(if ($Pilot) {$Pilot} else {'the roster''s default'})"
    $r += "- tone: $(if ($tone) {$tone -replace '^hdtex: ', ''} else {'exact keys (no tone fit was needed)'})"
    $r += ""
    if ($sweep.Count) {
        $r += "## MechLab: $($CamoRows -join ', ') camouflage rows per 'Mech"
        $r += ""
        $r += "| IA row | 'Mech | base | recognised | missed camo rows |"
        $r += "|---|---|---|---|---|"
        foreach ($e in $sweep) {
            $base = if ($e.Base) { $e.Base } else { '(none)' }
            $ok = ($e.Hits | ForEach-Object { $_ -replace '^camo row (\d+)( \(ready-made\))?: (painted skin )?textures\\@a\w+\.tga \+ ', 'row $1: ' }) -join '<br>'
            if (-not $ok) { $ok = '(nothing)' }
            $miss = ($e.Misses | ForEach-Object { "row $_" }) -join ', '
            $r += "| $($e.Row) | $($e.Name) | $base | $ok | $miss |"
        }
        $painted = @($sweep | Where-Object { $_.Base -and $_.Base -ne '(ready-made)' })
        $r += ""
        $r += "$($painted.Count) of $($sweep.Count) rows recognised a painted skin."
        $none = @($sweep | Where-Object { -not $_.Base })
        if ($none.Count) {
            $r += ""
            $r += "Rows with no skin recognised at all (not recognised, or the row was not selected): $(($none | ForEach-Object { "$($_.Row) $($_.Name)" }) -join ', ')"
        }
    }
    if ($allCamosRows.Count) {
        $r += ""
        $r += "## Every camouflage on the Mad Cat"
        $r += ""
        $codes = @($allCamosRows | Where-Object { $_.Code })
        $r += "$($codes.Count) of $($allCamosRows.Count) camo rows recognised."
        $r += ""
        $r += "| camo row | code |"
        $r += "|---|---|"
        foreach ($c in $allCamosRows) {
            $r += "| $($c.Row) | $(if ($c.Code) {$c.Code} else {'-'}) |"
        }
        $noneCode = @($allCamosRows | Where-Object { -not $_.Code })
        if ($noneCode.Count) {
            $r += ""
            $r += "Camo rows not recognised: $(($noneCode | ForEach-Object { $_.Row }) -join ', ')"
        }
    }
    if ($missionLines.Count) {
        $r += ""
        $r += "## Mission (Eaton - Merc Alley): painted skins by size"
        $r += ""
        $bySize = @{}
        foreach ($l in $missionLines) {
            if ($l -match '\((\d+)x(\d+)') {
                $k = [int]$Matches[1]
                if (-not $bySize.ContainsKey($k)) { $bySize[$k] = 0 }
                $bySize[$k]++
            }
        }
        foreach ($s in ($bySize.Keys | Sort-Object)) { $r += "- $s px: $($bySize[$s]) recognised uploads" }
        $r += ""
        $r += '```'
        $r += @($missionLines | Select-Object -First 60)
        $r += '```'
    }
    $r += ""
    $r += "Output: $OutDir"
    $report = Join-Path $OutDir 'report.md'
    Set-Content -LiteralPath $report -Value ($r -join "`r`n")
    Write-Output "Report: $report"
    Write-Output "Output: $OutDir"
}
