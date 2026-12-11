<#
.SYNOPSIS
Development-only: runs the DirectDraw / Direct3D 7 API census (issue #70)
through the menus, the MechLab and Instant Action missions.

.DESCRIPTION
Turns on [debug] automation, d3d_census (and with -Trace, d3d_trace) in the
install's mw4hook.ini, then drives the game in-process (Send-Mw4Automation.ps1;
the real cursor, focus and desktop are never touched):

  session 1: Main Menu, Options > Video, Instant Action, its MechLab, then a
             Day mission (drive, twist, fire)
  session 2: Instant Action at Night, the same mission

Each session's mw4hook-census-<pid>.txt and logs are copied to -OutDir with
frame captures, and the census tables are summed into census-total.txt.
The install's mw4hook.ini and intro movies are restored afterwards, and the
game is never left running.

Run it on a fresh extraction with the current build installed
(tools/Reset-Mw4TestInstall.ps1, then mw4patch.exe install).
#>
[CmdletBinding()]
param(
    [string]$Install = (Join-Path (Split-Path -Parent $PSScriptRoot) 'MekTek\Mechwarrior Mercenaries - Mektek Mekpak'),
    [string]$OutDir = '',
    [switch]$Trace,
    # The same route with the census off: frame captures of the normal path.
    [switch]$Baseline,
    [int]$DriveSeconds = 30
)

$ErrorActionPreference = 'Stop'
$install = [IO.Path]::GetFullPath($Install)
if (-not $OutDir) {
    $OutDir = Join-Path (Split-Path -Parent $PSScriptRoot) ("artifacts\census\" + (Get-Date -Format 'yyyyMMdd-HHmmss'))
}
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$shotDir = Join-Path $OutDir 'shots'
New-Item -ItemType Directory -Force -Path $shotDir | Out-Null
Add-Type -AssemblyName System.Drawing

$ini = Join-Path $install 'mw4hook.ini'
if (-not (Test-Path -LiteralPath $ini)) { throw "mw4hook.ini not found in $install (install the patch first)" }
$iniBackup = Join-Path $OutDir 'mw4hook.ini.orig'
Copy-Item -LiteralPath $ini -Destination $iniBackup -Force

$script:gamePid = 0
$script:logPath = ''

function Write-Step([string]$Text) { Write-Output ("[{0:HH:mm:ss}] {1}" -f (Get-Date), $Text) }
function Get-GameProcesses { @(Get-Process MW4Mercs -ErrorAction SilentlyContinue) }
function Stop-Game {
    foreach ($round in 1..3) {
        $p = Get-GameProcesses
        if (-not $p) { if ($round -gt 1) { break }; Start-Sleep -Seconds 1; continue }
        $p | Stop-Process -Force -ErrorAction SilentlyContinue
        Start-Sleep -Seconds 4
    }
    Get-Process WerFault -ErrorAction SilentlyContinue | Where-Object { $_.MainWindowTitle -match 'MechWarrior|MW4' } |
        Stop-Process -Force -ErrorAction SilentlyContinue
}
function Read-Log {
    if (-not $script:logPath -or -not (Test-Path -LiteralPath $script:logPath)) { return @() }
    $stream = [IO.File]::Open($script:logPath, 'Open', 'Read', 'ReadWrite')
    try { return @([IO.StreamReader]::new($stream).ReadToEnd() -split "`r?`n") } finally { $stream.Dispose() }
}
function Get-LogMark { @(Read-Log).Count }
function Get-LogSince([int]$Mark) {
    $all = Read-Log
    if ($Mark -ge $all.Count) { return @() }
    return @($all[$Mark..($all.Count - 1)])
}
function Assert-Running {
    if (-not (Get-Process -Id $script:gamePid -ErrorAction SilentlyContinue)) { throw "GAME: exited (pid $script:gamePid)" }
}
function Wait-Log([string]$Pattern, [int]$Mark, [double]$TimeoutSeconds = 20, [switch]$NoThrow) {
    $deadline = (Get-Date).AddSeconds($TimeoutSeconds)
    do {
        Assert-Running
        $hit = Get-LogSince $Mark | Where-Object { $_ -match $Pattern } | Select-Object -First 1
        if ($hit) { return $hit }
        Start-Sleep -Milliseconds 250
    } while ((Get-Date) -lt $deadline)
    if ($NoThrow) { return $null }
    throw "no log line /$Pattern/ within $TimeoutSeconds s"
}
function Send-Game([string[]]$Commands, [int]$TimeoutSeconds = 300) {
    Assert-Running
    & (Join-Path $PSScriptRoot 'Send-Mw4Automation.ps1') -Install $install -Command $Commands -ShotDir $shotDir `
        -TimeoutSeconds $TimeoutSeconds 2>&1 | Out-Null
}
$script:shotCount = 0
function Save-Shot([string]$Name) {
    $script:shotCount++
    $file = '{0:D3}-{1}.bmp' -f $script:shotCount, $Name
    Send-Game @("shot $file")
    $bmp = Join-Path $install $file
    $png = Join-Path $shotDir ([IO.Path]::ChangeExtension($file, '.png'))
    for ($i = 0; $i -lt 20 -and -not (Test-Path -LiteralPath $png); $i++) {
        Start-Sleep -Milliseconds 250
        if (Test-Path -LiteralPath $bmp) {
            Start-Sleep -Milliseconds 300
            $image = [System.Drawing.Image]::FromFile($bmp)
            $image.Save($png, [System.Drawing.Imaging.ImageFormat]::Png)
            $image.Dispose()
            Remove-Item -LiteralPath $bmp -Force
        }
    }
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
    MainInstantAction = 387, 243; MainOptions = 387, 303
    RosterStart = 678, 561
    OptVideoTab = 252, 79; OptOk = 677, 559
    IaLaunch = 385, 341; IaMechLab = 680, 548; IaLabClose = 712, 578; IaTime = 477, 491
}

function Start-Session([string]$Tag) {
    Stop-Game
    # The hook's logs are in mw4hook-logs\, the census files in the game folder.
    Get-ChildItem -LiteralPath $install, (Join-Path $install 'mw4hook-logs') -Filter 'mw4hook-*' -File -ErrorAction SilentlyContinue |
        Where-Object { $_.Name -match '^mw4hook-(\d+|ddraw-\d+|census-\d+)\.(log|txt)$|^mw4hook-census-soft.*\.bmp$' } | Remove-Item -Force
    Start-Process -FilePath (Join-Path $install 'MechWarrior 4 Mercenaries (Windowed).lnk') | Out-Null
    $deadline = (Get-Date).AddSeconds(90)
    while ((Get-Date) -lt $deadline -and -not $script:gamePid) {
        Start-Sleep -Milliseconds 500
        foreach ($p in Get-GameProcesses) {
            $log = Join-Path $install "mw4hook-logs\mw4hook-$($p.Id).log"
            if ((Test-Path -LiteralPath $log) -and (Select-String -LiteralPath $log -Pattern 'auto: automation enabled' -Quiet)) {
                $script:gamePid = $p.Id
                $script:logPath = $log
            }
        }
    }
    if (-not $script:gamePid) { throw "GAME: did not start (session $Tag)" }
    Write-Step "session $Tag`: game pid $script:gamePid"
    $hit = Wait-Log 'script: load (MainMenu|PilotEntry)\.script' 0 120
    if ($hit -match 'PilotEntry') {
        Start-Sleep -Seconds 3
        Invoke-Ui 'Roster START' (@('activate') + (Click $ui.RosterStart)) 'script: load MainMenu\.script' 15
    }
    Start-Sleep -Seconds 2
    Send-Game @('activate')
}

function Save-Session([string]$Tag) {
    Start-Sleep -Seconds 6  # the census file is rewritten every 5 s
    foreach ($f in Get-ChildItem -LiteralPath $install, (Join-Path $install 'mw4hook-logs') -File -ErrorAction SilentlyContinue | Where-Object { $_.Name -match "^mw4hook-(ddraw-|census-)?$($script:gamePid)\.(log|txt)$" }) {
        Copy-Item -LiteralPath $f.FullName -Destination (Join-Path $OutDir "$Tag-$($f.Name)") -Force
        if ($f.Name -like 'mw4hook-census-*') { Remove-Item -LiteralPath $f.FullName -Force }
    }
    # Software render targets saved by the census (system-memory textures
    # that blade.dll draws itself).
    foreach ($f in Get-ChildItem -LiteralPath $install -File -Filter 'mw4hook-census-soft*.bmp') {
        $png = Join-Path $shotDir "$Tag-$([IO.Path]::GetFileNameWithoutExtension($f.Name)).png"
        $image = [System.Drawing.Image]::FromFile($f.FullName)
        $image.Save($png, [System.Drawing.Imaging.ImageFormat]::Png)
        $image.Dispose()
        Remove-Item -LiteralPath $f.FullName -Force
    }
    Stop-Game
    $script:gamePid = 0
    $script:logPath = ''
}

function Invoke-Mission([string]$Tag) {
    $mark = Get-LogMark
    Invoke-Ui 'Instant Action > LAUNCH' (Click $ui.IaLaunch) 'script: load Loading\.script' 20 3
    Wait-Log '^gos_SetScreenMode \d+x\d+ -> (?!800x600)\d+x\d+x\d+' $mark 120 | Out-Null
    Start-Sleep -Seconds 20  # the intro camera
    Send-Game @('activate')
    Save-Shot "$Tag-start"
    # Throttle up (stock MW4: W held raises the throttle), twist, fire.
    Send-Game @('keydown 87', 'wait 2500', 'keyup 87')
    $end = (Get-Date).AddSeconds($DriveSeconds)
    $n = 0
    while ((Get-Date) -lt $end) {
        $n++
        Send-Game @('mouse 300 0 800', 'click', 'wait 300', 'click', 'mouse -300 0 800', 'key 13 100', 'wait 1500')
        if ($n % 3 -eq 0) { Save-Shot "$Tag-drive$n" }
    }
    Send-Game @('key 88 100')  # X: stop
    Save-Shot "$Tag-end"
}

try {
    $text = Get-Content -LiteralPath $ini -Raw
    $text = [regex]::Replace($text, '(?ms)\r?\n*^\[debug\]\r?\n(?:(?!^\[).)*', "`r`n")
    $debug = "[debug]`r`nautomation=1`r`n" + $(if (-not $Baseline) { "d3d_census=1`r`n" } else { '' }) +
        $(if ($Trace) { "d3d_trace=1`r`n" } else { '' })
    Set-Content -LiteralPath $ini -Value ($text.TrimEnd() + "`r`n`r`n" + $debug) -NoNewline
    & (Join-Path $PSScriptRoot 'Set-Mw4IntroSkip.ps1') -Install $install | Out-Null

    # Session 1: menus, MechLab, Day mission.
    Start-Session 'day'
    Save-Shot 'main-menu'
    Invoke-Ui 'Main Menu > Options' (Click $ui.MainOptions) 'script: load OM_Multi\.script' 20
    Start-Sleep -Seconds 2
    Send-Game (Click $ui.OptVideoTab)
    Start-Sleep -Seconds 2
    Save-Shot 'options-video'
    Invoke-Ui 'Options OK' (Click $ui.OptOk) 'script: load MainMenu\.script' 20
    Start-Sleep -Seconds 2
    Invoke-Ui 'Main Menu > Instant Action' (Click $ui.MainInstantAction) '^shell: 1 ->' 20
    Start-Sleep -Seconds 3
    Save-Shot 'instant-action'
    $mark = Get-LogMark
    Send-Game (Click $ui.IaMechLab)
    Start-Sleep -Seconds 6
    Save-Shot 'mechlab'
    Send-Game (@('mouse 400 0 1500') + (Click $ui.IaLabClose))
    Start-Sleep -Seconds 4
    Invoke-Mission 'day'
    Save-Session 'day'

    # Session 2: Night mission.
    Start-Session 'night'
    Invoke-Ui 'Main Menu > Instant Action' (Click $ui.MainInstantAction) '^shell: 1 ->' 20
    Start-Sleep -Seconds 3
    # Time of day droplist: Day, Night, ... (2 rows shown).
    Send-Game @("smove $($ui.IaTime[0]) $($ui.IaTime[1])", 'wait 400', 'click', 'wait 700', 'key 38 10 6', 'key 40 10 1', 'key 13 10', 'wait 700')
    $time = Read-Log | Where-Object { $_ -match '^shell: (7|70) ->' } | Select-Object -Last 1
    Write-Step "time of day: $time"
    Invoke-Mission 'night'
    Save-Session 'night'
} finally {
    Stop-Game
    Copy-Item -LiteralPath $iniBackup -Destination $ini -Force
    & (Join-Path $PSScriptRoot 'Set-Mw4IntroSkip.ps1') -Install $install -Restore | Out-Null
    foreach ($leftover in 'mw4hook-scripts', 'mw4hook-cmd.txt', 'mw4hook-cmd.busy', 'mw4hook-shot.req') {
        $p = Join-Path $install $leftover
        if (Test-Path -LiteralPath $p) { Remove-Item -LiteralPath $p -Recurse -Force }
    }
}

# The census must not change what the game draws: a capture that is one flat
# colour means draws were lost (a census bug), so the run does not count.
$flat = @()
foreach ($png in Get-ChildItem -LiteralPath $shotDir -Filter '0*.png') {
    $bmp = [System.Drawing.Bitmap]::FromFile($png.FullName)
    try {
        $colors = [System.Collections.Generic.HashSet[int]]::new()
        for ($y = 0; $y -lt $bmp.Height; $y += [math]::Max(1, [int]($bmp.Height / 40))) {
            for ($x = 0; $x -lt $bmp.Width; $x += [math]::Max(1, [int]($bmp.Width / 40))) {
                [void]$colors.Add($bmp.GetPixel($x, $y).ToArgb())
            }
        }
        if ($colors.Count -lt 8) { $flat += $png.Name }
    } finally {
        $bmp.Dispose()
    }
}
if ($flat) {
    Write-Step "WARNING: flat frame captures (draws lost?): $($flat -join ', ')"
} else {
    Write-Step 'frame captures: all show content'
}

# Sum the sessions' census tables.
$totals = [ordered]@{}
$columns = 6
foreach ($file in Get-ChildItem -LiteralPath $OutDir -Filter '*-mw4hook-census-*.txt') {
    foreach ($line in Get-Content -LiteralPath $file.FullName) {
        if ($line -match '^(\S+::\S+(?: \(\+aliases\))?)\s+((?:\d+\s+){5}\d+)\s*$') {
            $name = $Matches[1]
            $vals = @($Matches[2].Trim() -split '\s+' | ForEach-Object { [long]$_ })
            if (-not $totals.Contains($name)) { $totals[$name] = [long[]]::new($columns) }
            for ($i = 0; $i -lt $columns; $i++) { $totals[$name][$i] += $vals[$i] }
        }
    }
}
$out = @('# census total (all sessions)', ('{0,-48} {1,12} {2,12} {3,12} {4,12} {5,12} {6,12}' -f 'method', 'shell.game', 'shell.other', 'mission.game', 'mission.other', 'unk.game', 'unk.other'))
foreach ($k in $totals.Keys) {
    $v = $totals[$k]
    $out += '{0,-48} {1,12} {2,12} {3,12} {4,12} {5,12} {6,12}' -f $k, $v[0], $v[1], $v[2], $v[3], $v[4], $v[5]
}
$out | Set-Content -LiteralPath (Join-Path $OutDir 'census-total.txt')
Write-Step "census: $OutDir"
