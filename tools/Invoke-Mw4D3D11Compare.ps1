<#
.SYNOPSIS
Development-only: runs the same route on the Direct3D 7 path and the
Direct3D 11 backend (issue #70) and compares the frames.

.DESCRIPTION
For each backend ([graphics] backend=d3d7 / d3d11 in mw4hook.ini) the game
is started with [debug] automation=1 and driven in-process
(Send-Mw4Automation.ps1; the real cursor, focus and desktop are never
touched): Main Menu, Options > Video, Instant Action and its MechLab.
Each stop saves two captures: <name>.raw.png, the game's render target 1:1
before any window scaling, and <name>.png, the window as shown.

The raw captures of the two backends are then compared pixel by pixel:
the share of pixels that differ (any channel by more than -Tolerance), the
mean and maximum difference, and a diff image (differences amplified) per
frame. Output: artifacts\d3d11-compare\<time>\ (d3d7\, d3d11\, diff\,
compare.txt, the logs).

With -DeployBuild the freshly built artifacts\hook\ddraw.dll and dinput.dll
are copied into the install for the run and the installed ones are put
back afterwards. The install's mw4hook.ini and intro movies are always
restored, and the game is never left running.
#>
[CmdletBinding()]
param(
    [string]$Install = (Join-Path (Split-Path -Parent $PSScriptRoot) 'MekTek\Mechwarrior Mercenaries - Mektek Mekpak'),
    [string]$OutDir = '',
    [ValidateSet('d3d7', 'd3d11')][string[]]$Backend = @('d3d7', 'd3d11'),
    [switch]$DeployBuild,
    [int]$Tolerance = 8
)

$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
$install = [IO.Path]::GetFullPath($Install)
if (-not $OutDir) {
    $OutDir = Join-Path $repo ("artifacts\d3d11-compare\" + (Get-Date -Format 'yyyyMMdd-HHmmss'))
}
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
Add-Type -AssemblyName System.Drawing

$ini = Join-Path $install 'mw4hook.ini'
if (-not (Test-Path -LiteralPath $ini)) { throw "mw4hook.ini not found in $install (install the patch first)" }
$iniBackup = Join-Path $OutDir 'mw4hook.ini.orig'
Copy-Item -LiteralPath $ini -Destination $iniBackup -Force

$script:gamePid = 0
$script:logPath = ''
$script:shotDir = ''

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
    & (Join-Path $PSScriptRoot 'Send-Mw4Automation.ps1') -Install $install -Command $Commands -ShotDir $script:shotDir `
        -TimeoutSeconds $TimeoutSeconds 2>&1 | Out-Null
}
function Save-OneShot([string]$File) {
    Send-Game @("shot $File")
    $bmp = Join-Path $install $File
    $png = Join-Path $script:shotDir ($File -replace '\.bmp$', '.png')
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
    if (-not (Test-Path -LiteralPath $png)) { Write-Step "  no capture: $File" }
}
function Save-Shot([string]$Name) {
    Save-OneShot "$Name.raw.bmp"
    Save-OneShot "$Name.bmp"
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
    IaMechLab = 680, 548
}

function Set-Backend([string]$Name) {
    $text = Get-Content -LiteralPath $iniBackup -Raw
    foreach ($section in 'debug', 'graphics') {
        $text = [regex]::Replace($text, "(?ms)\r?\n*^\[$section\]\r?\n(?:(?!^\[).)*", "`r`n")
    }
    $text = $text.TrimEnd() + "`r`n`r`n[graphics]`r`nbackend=$Name`r`n`r`n[debug]`r`nautomation=1`r`n"
    Set-Content -LiteralPath $ini -Value $text -NoNewline
}

function Start-Session([string]$Tag) {
    Stop-Game
    Get-ChildItem -LiteralPath (Join-Path $install 'mw4hook-logs') -Filter 'mw4hook-*' -ErrorAction SilentlyContinue |
        Where-Object { $_.Name -match '^mw4hook-(\d+|ddraw-\d+)\.log$' } | Remove-Item -Force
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
    if (-not $script:gamePid) { throw "GAME: did not start ($Tag)" }
    Write-Step "$Tag`: game pid $script:gamePid"
    $hit = Wait-Log 'script: load (MainMenu|PilotEntry)\.script' 0 120
    if ($hit -match 'PilotEntry') {
        Start-Sleep -Seconds 3
        Invoke-Ui 'Roster START' (@('activate') + (Click $ui.RosterStart)) 'script: load MainMenu\.script' 15
    }
    Start-Sleep -Seconds 3
    Send-Game @('activate')
}

function Save-Logs([string]$Tag) {
    foreach ($f in Get-ChildItem -LiteralPath (Join-Path $install "mw4hook-logs") -File -ErrorAction SilentlyContinue | Where-Object { $_.Name -match "^mw4hook-(ddraw-)?$($script:gamePid)\.log$" }) {
        Copy-Item -LiteralPath $f.FullName -Destination (Join-Path $OutDir "$Tag-$($f.Name)") -Force
    }
}

# Pixel comparison of two images of the same size (32-bit pixel arrays).
Add-Type -TypeDefinition @'
using System;
public static class Mw4FrameDiff {
    public static string Compare(byte[] pa, byte[] pb, byte[] pd, int stride, int w, int h, int tolerance) {
        long differ = 0, sum = 0;
        int max = 0;
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                int o = y * stride + x * 4;
                int m = 0;
                for (int c = 0; c < 3; c++) {
                    int d = Math.Abs(pa[o + c] - pb[o + c]);
                    sum += d;
                    if (d > m) m = d;
                }
                if (m > max) max = m;
                if (m > tolerance) differ++;
                byte v = (byte)Math.Min(255, m * 4);
                pd[o] = pd[o + 1] = pd[o + 2] = v;
                pd[o + 3] = 255;
            }
        }
        double total = (double)w * h;
        return string.Format("{0}x{1}  differ {2,6:0.00}%  mean {3,6:0.000}  max {4,3}",
            w, h, 100.0 * differ / total, sum / (total * 3), max);
    }
}
'@

function Get-Pixels([string]$Path) {
    $bmp = [System.Drawing.Bitmap]::new($Path)
    try {
        $rect = [System.Drawing.Rectangle]::new(0, 0, $bmp.Width, $bmp.Height)
        $data = $bmp.LockBits($rect, 'ReadOnly', 'Format32bppArgb')
        $bytes = [byte[]]::new($data.Stride * $bmp.Height)
        [Runtime.InteropServices.Marshal]::Copy($data.Scan0, $bytes, 0, $bytes.Length)
        $bmp.UnlockBits($data)
        return [pscustomobject]@{ Width = $bmp.Width; Height = $bmp.Height; Stride = $data.Stride; Bytes = $bytes }
    } finally {
        $bmp.Dispose()
    }
}

function Compare-Frame([string]$A, [string]$B, [string]$DiffPath) {
    $pa = Get-Pixels $A
    $pb = Get-Pixels $B
    if ($pa.Width -ne $pb.Width -or $pa.Height -ne $pb.Height) {
        return "size $($pa.Width)x$($pa.Height) vs $($pb.Width)x$($pb.Height)"
    }
    $pd = [byte[]]::new($pa.Bytes.Length)
    $result = [Mw4FrameDiff]::Compare($pa.Bytes, $pb.Bytes, $pd, $pa.Stride, $pa.Width, $pa.Height, $Tolerance)
    $out = [System.Drawing.Bitmap]::new($pa.Width, $pa.Height, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    try {
        $rect = [System.Drawing.Rectangle]::new(0, 0, $pa.Width, $pa.Height)
        $data = $out.LockBits($rect, 'WriteOnly', 'Format32bppArgb')
        [Runtime.InteropServices.Marshal]::Copy($pd, 0, $data.Scan0, $pd.Length)
        $out.UnlockBits($data)
        $out.Save($DiffPath, [System.Drawing.Imaging.ImageFormat]::Png)
    } finally {
        $out.Dispose()
    }
    return $result
}

$deployed = @()
try {
    if ($DeployBuild) {
        foreach ($dll in 'ddraw.dll', 'dinput.dll') {
            $target = Join-Path $install $dll
            Copy-Item -LiteralPath $target -Destination (Join-Path $OutDir "$dll.installed") -Force
            Copy-Item -LiteralPath (Join-Path $repo "artifacts\hook\$dll") -Destination $target -Force
            $deployed += $dll
        }
        Write-Step 'deployed artifacts\hook build'
    }
    & (Join-Path $PSScriptRoot 'Set-Mw4IntroSkip.ps1') -Install $install | Out-Null

    foreach ($b in $Backend) {
        $script:shotDir = Join-Path $OutDir $b
        New-Item -ItemType Directory -Force -Path $script:shotDir | Out-Null
        Set-Backend $b
        try {
            Start-Session $b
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
            Send-Game (Click $ui.IaMechLab)
            Start-Sleep -Seconds 6
            Save-Shot 'mechlab'
        } catch {
            Write-Step "$b`: $($_.Exception.Message)"
        } finally {
            if ($script:gamePid) { Save-Logs $b }
            Stop-Game
            $script:gamePid = 0
            $script:logPath = ''
        }
    }
} finally {
    Stop-Game
    Copy-Item -LiteralPath $iniBackup -Destination $ini -Force
    & (Join-Path $PSScriptRoot 'Set-Mw4IntroSkip.ps1') -Install $install -Restore | Out-Null
    foreach ($dll in $deployed) {
        Copy-Item -LiteralPath (Join-Path $OutDir "$dll.installed") -Destination (Join-Path $install $dll) -Force
    }
    foreach ($leftover in 'mw4hook-scripts', 'mw4hook-cmd.txt', 'mw4hook-cmd.busy', 'mw4hook-shot.req') {
        $p = Join-Path $install $leftover
        if (Test-Path -LiteralPath $p) { Remove-Item -LiteralPath $p -Recurse -Force }
    }
}

if ($Backend.Count -eq 2) {
    $diffDir = Join-Path $OutDir 'diff'
    New-Item -ItemType Directory -Force -Path $diffDir | Out-Null
    $lines = @("# raw render-target comparison, d3d7 vs d3d11 (tolerance $Tolerance)")
    foreach ($a in Get-ChildItem -LiteralPath (Join-Path $OutDir 'd3d7') -Filter '*.raw.png') {
        $b = Join-Path (Join-Path $OutDir 'd3d11') $a.Name
        if (-not (Test-Path -LiteralPath $b)) { $lines += '{0,-24} missing on d3d11' -f $a.BaseName; continue }
        $result = Compare-Frame $a.FullName $b (Join-Path $diffDir $a.Name)
        $lines += '{0,-24} {1}' -f ($a.Name -replace '\.raw\.png$', ''), $result
    }
    $lines | Set-Content -LiteralPath (Join-Path $OutDir 'compare.txt')
    $lines | ForEach-Object { Write-Output $_ }
}
Write-Step "output: $OutDir"
