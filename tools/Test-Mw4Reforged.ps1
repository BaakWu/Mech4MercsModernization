[CmdletBinding()]
param(
    # A command-line installer (mw4patch.exe) with the Reforged pack appended
    # (tools\Add-Mw4ReforgedPack.ps1). The GUI installer's Reforged checkbox
    # runs the same code.
    [Parameter(Mandatory = $true)][string]$Installer,
    [string]$Install = '',
    # Skip the fresh MekTek.rar extraction (the folder must be unpatched).
    [switch]$NoReset
)

# Reforged test (issue #64). The release regression test (Test-Mw4Regression)
# covers Classic. This test reaches missions through MW4Engine's MW4HOOK_IA
# and drives them with keys and the automation's drive / mouse commands;
# menu clicks work under Reforged too (RF-MENU, docs/HOOK.md). Steps:
#   RF-INST    fresh extraction, install with --reforged: files, record,
#              renderer=reforged, no game file changed
#   RF-LOAD    the game starts with MW4Engine loaded by our version.dll
#   RF-MAP     Instant Action on New Exford (trop01): the HD map is read
#              from mw4patch-reforged\maps
#   RF-DRIVE   MW5 throttle and Throttle Decay in the mission
#   RF-AIM     aim point: the torso reaches it, the legs do not turn
#   RF-MARKER  the aim-point overlay window is shown
#   RF-WINDOW  Alt+Enter: framed <-> borderless, saved in mw4hook.ini
#   RF-MENU    scripted menu clicks: Main Menu > Options > Video, the
#              Windowed checkbox twice (saved in mw4hook.ini), OK
#   RF-OPT     Options > Game: Throttle Decay off, Gyro Aim on, saved
#   RF-CLASSIC renderer=classic + main menu -> the game restarts in Classic
#   RF-SWITCH  Classic, the main menu's REFORGED box -> restarts in Reforged
#   RF-OFF     update with --no-reforged: the pack is removed, Classic
#   RF-UNINST  reinstall with --reforged, uninstall: the folder matches the
#              full manifest and holds no file outside it
$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
Set-Location $repo
if (-not $Install) { $Install = Join-Path $repo 'MekTek\Mechwarrior Mercenaries - Mektek Mekpak' }
$Installer = (Resolve-Path $Installer).Path
$results = [ordered]@{}
function Result([string]$id, [bool]$ok, [string]$detail) {
    $results[$id] = [pscustomobject]@{ Ok = $ok; Detail = $detail }
    Write-Host ("{0,-10} {1}  {2}" -f $id, ($(if ($ok) { 'PASS' } else { 'FAIL' })), $detail)
}
function Games { @(Get-Process MW4Mercs -ErrorAction SilentlyContinue) }
function Stop-Games { Games | Stop-Process -Force; Start-Sleep 2 }
function HookLog([int]$procId) { Join-Path $Install "mw4hook-$procId.log" }
function Lines([int]$procId, [string]$pattern) {
    $log = HookLog $procId
    if (Test-Path $log) { @(Select-String -Path $log -Pattern $pattern | ForEach-Object Line) } else { @() }
}
function Set-PatchIni([hashtable]$values) {
    $ini = Join-Path $Install 'mw4patch.ini'
    $t = [IO.File]::ReadAllText($ini)
    foreach ($k in $values.Keys) {
        $section, $key = $k -split '\.', 2
        if ($t -match "(?m)^$([regex]::Escape($key))=") {
            $t = [regex]::Replace($t, "(?m)^$([regex]::Escape($key))=.*$", "$key=$($values[$k])")
        } elseif ($t -match "(?m)^\[$([regex]::Escape($section))\]") {
            $t = [regex]::Replace($t, "(?m)^\[$([regex]::Escape($section))\]\r?$", "[$section]`r`n$key=$($values[$k])")
        } else {
            $t = $t.TrimEnd() + "`r`n`r`n[$section]`r`n$key=$($values[$k])`r`n"
        }
    }
    [IO.File]::WriteAllText($ini, $t)
}
function Start-Game([string]$ia = '') {
    if ($ia) { $env:MW4HOOK_IA = $ia }
    $p = Start-Process -FilePath (Join-Path $Install 'MW4Mercs.exe') -ArgumentList '-window' -WorkingDirectory $Install -PassThru
    Remove-Item Env:\MW4HOOK_IA -ErrorAction SilentlyContinue
    return $p
}
function Send([string[]]$commands, [int]$timeout = 120) {
    & (Join-Path $PSScriptRoot 'Send-Mw4Automation.ps1') -Install $Install -Command $commands -TimeoutSeconds $timeout | Out-Null
}
function Installer([string[]]$arguments) {
    $out = & $Installer @arguments 2>&1
    return [pscustomobject]@{ Code = $LASTEXITCODE; Text = ($out -join "`n") }
}
function Extra-Files {
    $stock = @{}
    foreach ($line in Get-Content (Join-Path $repo 'manifests\mw4-mercs-3.1c-full.sha256')) {
        if ($line -match '^\S+ \*(.+)$') { $stock[($Matches[1] -replace '/', '\').ToLowerInvariant()] = $true }
    }
    @(Get-ChildItem -LiteralPath $Install -Recurse -File -Force | ForEach-Object { $_.FullName.Substring($Install.Length + 1) } |
        Where-Object { -not $stock.ContainsKey($_.ToLowerInvariant()) })
}

Stop-Games
if (-not $NoReset) {
    pwsh -NoProfile -File (Join-Path $PSScriptRoot 'Reset-Mw4TestInstall.ps1') -Force | Select-Object -Last 2
}
$baseline = @(Extra-Files)

try {
    # RF-INST -------------------------------------------------------------
    $r = Installer @('install', $Install, '--yes', '--mw5', '--reforged')
    $record = @{}
    Get-Content (Join-Path $Install 'mw4patch-install.ini') -ErrorAction SilentlyContinue | ForEach-Object { if ($_ -match '^([^=]+)=(.*)$') { $record[$Matches[1]] = $Matches[2] } }
    $files = @($record.Keys | Where-Object { $_ -like 'reforged.file.*' })
    $maps = @(Get-ChildItem (Join-Path $Install 'mw4patch-reforged\maps') -Filter '*.mw4' -ErrorAction SilentlyContinue)
    $renderer = (Select-String -Path (Join-Path $Install 'mw4patch.ini') -Pattern '^renderer=(.*)').Matches.Groups[1].Value
    $manifest = pwsh -NoProfile -File (Join-Path $PSScriptRoot 'Test-Mw4Manifest.ps1') -Install $Install -Manifest (Join-Path $repo 'manifests\mw4-mercs-3.1c-full.sha256') 2>&1
    # By design (Classic too): imagehlp.dll set aside (#35) and the game's
    # shortcut pointed at the windowed launch (backed up, restored on uninstall).
    $text = $manifest -join "`n"
    $changed = @(([regex]::Match($text, '(?s)Mismatched files:\n(.*?)(\n\n|$)').Groups[1].Value -split "`n") |
        ForEach-Object { $_.Trim() } | Where-Object { $_ -and $_ -notmatch 'Shortcut to MW4Mercs\.exe\.lnk' })
    $gone = @(([regex]::Match($text, '(?s)Missing files:\n(.*?)(\n\n|$)').Groups[1].Value -split "`n") |
        ForEach-Object { $_.Trim() } | Where-Object { $_ -and $_ -notmatch 'imagehlp\.dll' })
    Result 'RF-INST' ($r.Code -eq 0 -and $record['reforged'] -eq '1' -and $files.Count -gt 900 -and $maps.Count -eq 5 -and
        $renderer -eq 'reforged' -and -not $changed -and -not $gone) `
        "exit $($r.Code), $($files.Count) files recorded, $($maps.Count) HD maps, renderer=$renderer, other game files changed: $(if ($changed -or $gone) { ($changed + $gone) -join ', ' } else { 'none' })"

    # RF-LOAD / RF-MAP / RF-DRIVE / RF-AIM / RF-MARKER / RF-WINDOW ----------
    Set-PatchIni @{ 'debug.automation' = '1'; 'controls.decay' = '1' }
    $p = Start-Game 'mech=Vulture;map=12'
    Start-Sleep -Seconds 55
    $loaded = (Lines $p.Id 'modules \(attach\): mw4hook.dll: (.*)') -notmatch 'not loaded'
    Result 'RF-LOAD' ([bool]$loaded -and -not $p.HasExited) "$(if ($loaded) { $loaded[0] } else { 'mw4hook.dll not loaded' })"
    $hdmap = Lines $p.Id 'opens .*trop01\.mw4 -> .*mw4patch-reforged\\maps\\trop01\.mw4'
    Result 'RF-MAP' ([bool]$hdmap) "$(if ($hdmap) { 'trop01.mw4 read from mw4patch-reforged\maps' } else { 'the stock map was read' })"

    Send @('log rf: drive', 'drive forward 2000', 'wait 4000', 'log rf: drive end')
    $t = @(Lines $p.Id 'controls: t=[\d.]+ throttle ([-+\d.]+) keys (\S+)' | ForEach-Object { [regex]::Match($_, 'throttle ([-+\d.]+) keys (\S+)') } |
        ForEach-Object { [pscustomobject]@{ Value = [double]$_.Groups[1].Value; Keys = $_.Groups[2].Value } })
    $peak = ($t | Measure-Object Value -Maximum).Maximum
    $end = $t | Select-Object -Last 1
    Result 'RF-DRIVE' ($peak -gt 0.5 -and $end -and [math]::Abs($end.Value) -le 0.02) "peak $peak, then $(if ($end) { $end.Value } else { 'nothing' }) after release (Throttle Decay on)"

    Send @('log rf: aim', 'mouse -1500 0 300', 'wait 6000', 'log rf: aim end')
    $aimLines = @(Lines $p.Id '^aim: t=')
    $last = $aimLines | Select-Object -Last 1
    $target = [double]([regex]::Match($last, 'target=([-+\d.]+)').Groups[1].Value)
    $torso = [double]([regex]::Match($last, 'torso=([-+\d.]+)').Groups[1].Value)
    $headings = @($aimLines | Select-Object -Last 120 | ForEach-Object { [double]([regex]::Match($_, 'heading=([-+\d.]+)').Groups[1].Value) })
    $spread = ($headings | Measure-Object -Maximum).Maximum - ($headings | Measure-Object -Minimum).Minimum
    Result 'RF-AIM' ([math]::Abs($target) -gt 0.3 -and [math]::Abs($torso - $target) -lt 0.05 -and $spread -lt 0.02) "aim point $target, torso $torso, legs moved $([math]::Round($spread, 4)) rad"

    Add-Type -TypeDefinition 'using System;using System.Text;using System.Runtime.InteropServices;public static class RfWin{public delegate bool P(IntPtr h,IntPtr l);[DllImport("user32.dll")]public static extern bool EnumWindows(P f,IntPtr l);[DllImport("user32.dll")]public static extern uint GetWindowThreadProcessId(IntPtr h,out uint p);[DllImport("user32.dll")]public static extern int GetClassName(IntPtr h,StringBuilder s,int n);[DllImport("user32.dll")]public static extern bool IsWindowVisible(IntPtr h);[DllImport("user32.dll")]public static extern bool GetClientRect(IntPtr h,out R r);public struct R{public int L,T,W,H;}public static IntPtr Find(uint pid,string c){IntPtr f=IntPtr.Zero;EnumWindows((h,l)=>{uint q;GetWindowThreadProcessId(h,out q);var s=new StringBuilder(64);GetClassName(h,s,64);if(q==pid&&s.ToString()==c){f=h;return false;}return true;},IntPtr.Zero);return f;}}' -ErrorAction SilentlyContinue
    $overlay = [RfWin]::Find([uint32]$p.Id, 'mw4patch_aim_marker')
    Result 'RF-MARKER' ($overlay -ne [IntPtr]::Zero -and [RfWin]::IsWindowVisible($overlay)) "overlay window $(if ($overlay -ne [IntPtr]::Zero) { 'shown' } else { 'missing' })"

    $engineIni = Join-Path $Install 'mw4hook.ini'
    $mode0 = (Select-String -Path $engineIni -Pattern '^mode=(.*)').Matches.Groups[1].Value
    Send @('altenter', 'wait 3000')
    $c1 = New-Object RfWin+R; [RfWin]::GetClientRect((Get-Process -Id $p.Id).MainWindowHandle, [ref]$c1) | Out-Null
    $mode1 = (Select-String -Path $engineIni -Pattern '^mode=(.*)').Matches.Groups[1].Value
    Send @('altenter', 'wait 3000')
    $c2 = New-Object RfWin+R; [RfWin]::GetClientRect((Get-Process -Id $p.Id).MainWindowHandle, [ref]$c2) | Out-Null
    $mode2 = (Select-String -Path $engineIni -Pattern '^mode=(.*)').Matches.Groups[1].Value
    Result 'RF-WINDOW' ($mode1 -ne $mode0 -and $mode2 -eq $mode0 -and $c1.W -ne $c2.W) "mode $mode0 -> $mode1 ($($c1.W)x$($c1.H)) -> $mode2 ($($c2.W)x$($c2.H))"
    $crash = Lines $p.Id '(?i)exception'   # not 'abl: script crash report ok'
    Stop-Games

    # RF-MENU: scripted menu clicks (smove maps into MW4Engine's 4:3 shell
    # picture). Main Menu > Options > Video, the Windowed checkbox twice, OK.
    $p = Start-Game
    Start-Sleep -Seconds 38
    $mode0 = (Select-String -Path $engineIni -Pattern '^mode=(.*)').Matches.Groups[1].Value
    Send @('key 27 100', 'wait 1500', 'key 27 100', 'wait 1500', 'key 27 100', 'wait 4000',
        'smove 387 303', 'wait 600', 'click', 'wait 3000', 'smove 252 79', 'wait 600', 'click', 'wait 1500',
        'smove 279 155', 'wait 600', 'click', 'wait 2500') 60
    $opened = [bool](Lines $p.Id 'script: load OM_Multi\.script')
    $mode1 = (Select-String -Path $engineIni -Pattern '^mode=(.*)').Matches.Groups[1].Value
    Send @('smove 279 155', 'wait 600', 'click', 'wait 2500') 30
    $mode2 = (Select-String -Path $engineIni -Pattern '^mode=(.*)').Matches.Groups[1].Value
    Send @('smove 677 559', 'wait 600', 'click', 'wait 3000') 30
    $back = @(Lines $p.Id 'script: load MainMenu\.script').Count -ge 2
    $switches = @(Lines $p.Id '^reforged: window -> ').Count
    Result 'RF-MENU' ($opened -and $mode1 -ne $mode0 -and $mode2 -eq $mode0 -and $switches -ge 2 -and $back) `
        "Options opened: $opened; Windowed checkbox: mode $mode0 -> $mode1 -> $mode2 ($switches window switches); back on the main menu: $back"

    # RF-OPT: Options > Game (the tab Options opens on): Throttle Decay off
    # (RF-DRIVE switched it on), Gyro Aim on, OK; saved in mw4patch.ini.
    Send @('smove 387 303', 'wait 600', 'click', 'wait 3000', 'smove 205 405', 'wait 600', 'click', 'wait 800',
        'smove 105 455', 'wait 600', 'click', 'wait 800', 'smove 677 559', 'wait 600', 'click', 'wait 3000') 60
    $decayLine = Lines $p.Id '^controls: throttle decay (on|off)' | Select-Object -Last 1
    $gyroLine = Lines $p.Id '^aim: gyro aim (on|off)' | Select-Object -Last 1
    $patchIni = [IO.File]::ReadAllText((Join-Path $Install 'mw4patch.ini'))
    $iniDecay = [regex]::Match($patchIni, '(?m)^decay=(\S*)').Groups[1].Value
    $iniGyro = [regex]::Match($patchIni, '(?m)^gyro=(\S*)').Groups[1].Value
    Result 'RF-OPT' ($decayLine -match 'off' -and $gyroLine -match 'on' -and $iniDecay -eq '0' -and $iniGyro -eq '1') `
        "Throttle Decay: '$decayLine', decay=$iniDecay; Gyro Aim: '$gyroLine', gyro=$iniGyro"
    Stop-Games

    # RF-CLASSIC: setting changed while Reforged runs; its main menu restarts
    $p = Start-Game
    Start-Sleep -Seconds 15
    Set-PatchIni @{ 'graphics.renderer' = 'classic' }
    Start-Sleep -Seconds 15
    try { Send @('key 27 100', 'wait 2000', 'key 27 100', 'wait 2000', 'key 27 100', 'wait 2000', 'key 27 100', 'wait 3000') 40 } catch { }
    $p.WaitForExit(30000) | Out-Null
    Start-Sleep -Seconds 12
    $next = Games | Where-Object Id -ne $p.Id | Select-Object -First 1
    $classic = $next -and ((Lines $next.Id 'modules \(attach\): mw4hook.dll: (.*)') -match 'not loaded')
    Result 'RF-CLASSIC' ([bool]$p.HasExited -and [bool]$classic) "Reforged process exited: $($p.HasExited); restarted without MW4Engine: $([bool]$classic)"

    # RF-SWITCH: Classic, the REFORGED box on the main menu ---------------
    if ($next) {
        Start-Sleep -Seconds 20
        try { Send @('key 27 100', 'wait 2000', 'key 27 100', 'wait 4000', 'smove 40 548', 'wait 600', 'click', 'wait 1500') 20 } catch { }
        $next.WaitForExit(30000) | Out-Null
        Start-Sleep -Seconds 12
        $third = Games | Where-Object { $_.Id -ne $next.Id } | Select-Object -First 1
        $reforged = $third -and ((Lines $third.Id 'modules \(attach\): mw4hook.dll: (.*)') -notmatch 'not loaded')
        Result 'RF-SWITCH' ([bool]$next.HasExited -and [bool]$reforged) "Classic process exited: $($next.HasExited); restarted with MW4Engine: $([bool]$reforged)"
    } else {
        Result 'RF-SWITCH' $false 'no Classic process to switch from'
    }
    Stop-Games
    Set-PatchIni @{ 'debug.automation' = '0' }

    # RF-OFF --------------------------------------------------------------
    $r = Installer @('install', $Install, '--yes', '--no-reforged')
    $renderer = (Select-String -Path (Join-Path $Install 'mw4patch.ini') -Pattern '^renderer=(.*)').Matches.Groups[1].Value
    $left = @('mw4hook.dll', 'version.dll', 'mw4patch-reforged', 'Content\TexturesHD', 'Content\Fonts', 'Content\TexturesCache') | Where-Object { Test-Path (Join-Path $Install $_) }
    Result 'RF-OFF' ($r.Code -eq 0 -and $renderer -eq 'classic' -and -not $left) "exit $($r.Code), renderer=$renderer, left: $(if ($left) { $left -join ', ' } else { 'nothing' })"

    # RF-UNINST -----------------------------------------------------------
    $r1 = Installer @('install', $Install, '--yes', '--reforged')
    $p = Start-Game
    Start-Sleep -Seconds 40   # MW4Engine writes its log and caches
    Stop-Games
    # The automation's own files (test aids, as Test-Mw4Regression's Disable-TestMode).
    foreach ($leftover in 'mw4hook-scripts', 'mw4hook-cmd.txt', 'mw4hook-cmd.busy', 'mw4hook-shot.req') {
        $path = Join-Path $Install $leftover
        if (Test-Path -LiteralPath $path) { Remove-Item -LiteralPath $path -Recurse -Force }
    }
    $r2 = Installer @('uninstall', $Install, '--yes')
    $manifest = pwsh -NoProfile -File (Join-Path $PSScriptRoot 'Test-Mw4Manifest.ps1') -Install $Install -Manifest (Join-Path $repo 'manifests\mw4-mercs-3.1c-full.sha256') 2>&1
    $bad = ($manifest | Select-String '(Missing|Mismatch)\s*:\s*([1-9]\d*)')
    $extra = @(Extra-Files | Where-Object { $_ -notin $baseline })
    Result 'RF-UNINST' ($r1.Code -eq 0 -and $r2.Code -eq 0 -and -not $bad -and -not $extra) `
        "install $($r1.Code), uninstall $($r2.Code); manifest $(if ($bad) { 'FAILED' } else { 'matches' }); extra files: $(if ($extra) { ($extra | Select-Object -First 8) -join ', ' } else { 'none' })"
} finally {
    Stop-Games
}

$failed = @($results.Values | Where-Object { -not $_.Ok }).Count
Write-Host ''
Write-Host "Reforged test: $($results.Count - $failed) passed, $failed failed"
if ($crash) { Write-Host "Exceptions in the mission log: $($crash.Count)" }
exit $failed
