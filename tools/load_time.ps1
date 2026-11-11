# Measures Killzone 2's campaign load headless: boots, confirms through the menus, and prints how long the loading
# screen lasted (the life of the game's "Loading Screen Thread": created at the New Campaign confirm, exits when the
# level starts), when the first menu was up, and the SPU interpreted shares.
# Test-run safety as tools\boot_headless.ps1 (BelowNormal, a timeout, headless, muted). Log: userdata\<tag>.err.log
#   tools\load_time.ps1 [-Tag kz2_load] [-Seconds 240] [-Exe build\rfom.exe] [-ProfileSeconds 12]
#                       [-ShotsAfterLoad 20,40] [-LevelSeconds 20] [-SkipIntro | -PlayIntro] [-NoPress] [-PressEvery 3]
# The presses follow the game's state, read from the log (not the clock: a visible run's pad starts 25 s later, after
# the startup precompile, and presses by the clock cut the intro movie and went on every 15 s inside the level,
# kz2_visible06_60): a cross through RFOM_PAD_LIVE every -PressEvery seconds while the front end waits for one, i.e.
# from the pad's start (-FirstPressAfter seconds after it when no movie has started: a new profile's language and
# gamma screens) until the "Loading Screen Thread" line is in the log. None while a movie plays, unless the intro is
# skipped: headless runs skip it (it is 219 s long), a -Visible run plays it; -SkipIntro / -PlayIntro say otherwise.
# No press after the load has started: the loading screen and the level get no input from this script.
# -NoPress: no presses at all (the owner plays). A caller's own RFOM_PAD_SCRIPT also turns the state presses off.
# RFOM_PAD_LOG=1 is set: the log names the source of every button edge ("pad log:" lines); edges that are not this
# script's are listed at the end.
# -ProfileSeconds n: a sampling-profiler window of n seconds starting 1 s into the loading screen (RFOM_PROFILE=key:n
# with a trigger file; the report is in the log, "[prof]" lines).
# -ProfileInLevel t: the window starts t seconds after the level started instead (frame-time headroom: which threads are busy).
# -ShotsAfterLoad t,...: screenshots that many seconds after the level started (gamedata\shots\auto\<tag>_<t>s.png,
# through RFOM_PAD_LIVE): the same wall-clock moments of the opening in two runs, e.g. game speed at 30 and at 60 fps.
# -LevelSeconds n: how long the level runs before the process is stopped (in-level frame and SPU statistics).
# -TraceInLevel t: an RFOM_SYNC_TRACE window (set that variable yourself: "0:<seconds>:<file>") opens t seconds after the
# level started, through RFOM_SYNC_TRACE_TRIGGER (frame timelines: tools\frame_trace.py).
# -Visible: in a window with sound, for a run the owner watches (ask first; the startup precompile runs as in any visible
# run; -Mute for silence). The pad script still confirms through the menus.
# Other switches come from the caller's environment (RFOM_FPS=60, RFOM_SPU_LOCKSTEP=64, ...).
param([string]$Tag = 'kz2_load', [int]$Seconds = 240, [string]$Exe = 'build\rfom.exe', [int]$ProfileSeconds = 0, [double]$ProfileInLevel = -1,
      [double[]]$ShotsAfterLoad = @(), [int]$LevelSeconds = 20, [string]$User = 'userdata', [string]$Title = 'NPEB00347',
      [switch]$Visible, [switch]$Mute, [double]$TraceInLevel = -1, [switch]$SkipIntro, [switch]$PlayIntro, [switch]$NoPress,
      [double]$PressEvery = 3, [double]$FirstPressAfter = 20)
$root = Split-Path $PSScriptRoot -Parent
Set-Location $root
if ($Visible -and -not $Mute) { Remove-Item Env:RFOM_MUTE -ErrorAction SilentlyContinue } else { $env:RFOM_MUTE = '1' }
$env:RFOM_LOG_TIME = '1'
if (-not $env:RFOM_PAD_LOG) { $env:RFOM_PAD_LOG = '1' }
$press = -not $NoPress -and -not $env:RFOM_PAD_SCRIPT
$skipIntro = if ($SkipIntro) { $true } elseif ($PlayIntro) { $false } else { -not $Visible }
$trigger = Join-Path $root "userdata\$Tag.profile_trigger"
if ($ProfileSeconds -gt 0) { $env:RFOM_PROFILE = "key:$ProfileSeconds"; $env:RFOM_PROFILE_TRIGGER = $trigger; Remove-Item $trigger -ErrorAction SilentlyContinue }
$traceTrigger = Join-Path $root "userdata\$Tag.trace_trigger"
Remove-Item $traceTrigger -ErrorAction SilentlyContinue
if ($TraceInLevel -ge 0) { $env:RFOM_SYNC_TRACE_TRIGGER = $traceTrigger }
$live = Join-Path $root "userdata\$Tag.live.txt"
$shots = [System.Collections.Generic.List[double]]::new()
$ShotsAfterLoad | Sort-Object | ForEach-Object { $shots.Add($_) }
Set-Content -Path $live -Value ''
$env:RFOM_PAD_LIVE = $live
if ($shots.Count) { New-Item -ItemType Directory -Force gamedata\shots\auto | Out-Null }
$out = "userdata\$Tag.log"; $err = "userdata\$Tag.err.log"
$a = @('--elf', "gamedata\$Title\PS3_GAME\USRDIR\EBOOT.elf", '--game', "gamedata\$Title", '--user', $User)
if (-not $Visible) { $a += '--headless' }
$sp = @{ FilePath = (Join-Path $root $Exe); ArgumentList = $a; PassThru = $true; RedirectStandardOutput = $out; RedirectStandardError = $err }
if (-not $Visible) { $sp.NoNewWindow = $true }
$p = Start-Process @sp
$p.PriorityClass = 'BelowNormal'
$sw = [Diagnostics.Stopwatch]::StartNew()
$triggered = $ProfileSeconds -le 0
$ended = 0.0
$padAt = -1.0; $movieAt = -1.0; $movieEndAt = -1.0; $lastPress = -1000.0
$pressed = [System.Collections.Generic.List[string]]::new()
while (-not $p.HasExited -and $sw.Elapsed.TotalSeconds -lt $Seconds) {
    Start-Sleep -Milliseconds 250
    $marks = @(Select-String -Path $err -Pattern 'cellPadInit\(|"MoviePlayerSourceFile"|"Loading Screen Thread"' -ErrorAction SilentlyContinue)
    $lines = @($marks | Where-Object { $_.Line -match '"Loading Screen Thread"' })
    if ($press -and $lines.Count -eq 0 -and ($marks | Where-Object { $_.Line -match 'cellPadInit\(' })) {
        # the front end: the pad is up, the load has not started
        $now = $sw.Elapsed.TotalSeconds
        if ($padAt -lt 0) { $padAt = $now }
        $started = @($marks | Where-Object { $_.Line -match '"MoviePlayerSourceFile": entry' }).Count
        $inMovie = $started -gt @($marks | Where-Object { $_.Line -match '"MoviePlayerSourceFile" exited' }).Count
        if ($inMovie -and $movieAt -lt 0) { $movieAt = $now }
        if (-not $inMovie -and $movieAt -ge 0) { $movieAt = -1.0; $movieEndAt = $now }
        $due = $now -ge $lastPress + $PressEvery
        if ($inMovie) { $due = $due -and $skipIntro -and $now -ge $movieAt + 2 }       # (the skip: once the movie runs)
        elseif ($started -eq 0) { $due = $due -and $now -ge $padAt + $FirstPressAfter }  # (screens before the intro)
        else { $due = $due -and $now -ge $movieEndAt + 1 }                              # (title screen and menus)
        if ($due) {
            Set-Content -Path $live -Value '0:cross'
            $lastPress = $now
            $pressed.Add(('{0:F1} s{1}' -f $now, $(if ($inMovie) { ' (intro skip)' } else { '' })))
        }
    }
    if (-not $triggered -and $ProfileInLevel -lt 0 -and $lines.Count -ge 1) { Start-Sleep -Seconds 1; Set-Content -Path $trigger -Value 'go'; $triggered = $true }
    if ($lines.Count -ge 2 -and $ended -eq 0) { $ended = $sw.Elapsed.TotalSeconds }
    if (-not $triggered -and $ProfileInLevel -ge 0 -and $ended -gt 0 -and $sw.Elapsed.TotalSeconds -ge $ended + $ProfileInLevel) { Set-Content -Path $trigger -Value 'go'; $triggered = $true }
    if ($TraceInLevel -ge 0 -and $ended -gt 0 -and $sw.Elapsed.TotalSeconds -ge $ended + $TraceInLevel -and -not (Test-Path $traceTrigger)) { Set-Content -Path $traceTrigger -Value 'go' }
    if ($ended -gt 0 -and $shots.Count -and $sw.Elapsed.TotalSeconds -ge $ended + $shots[0]) {
        Set-Content -Path $live -Value ('shot=gamedata\shots\auto\{0}_{1}s.png' -f $Tag, $shots[0])
        $shots.RemoveAt(0)
    }
    # (the level is in: it runs on for the in-level statistics, then the process is stopped)
    if ($ended -gt 0 -and $sw.Elapsed.TotalSeconds -gt $ended + $LevelSeconds + $ProfileSeconds) { break }
}
if (-not $p.HasExited) { Stop-Process -Id $p.Id -Force }
if ($press) { "presses by state (script clock): $($pressed.Count): $($pressed -join ', ')" } else { 'presses by state: off' }
$others = @(Select-String -Path $err -Pattern '\] pad log:' | Where-Object { $_.Line -notmatch '\(pad live\)' })
"input from other sources (pad log): $($others.Count) line(s)"
$others | Select-Object -First 12 | ForEach-Object { '  ' + $_.Line.Trim() }
$stamp = { param($l) [double]($l.Line.Trim().Split(' ')[0]) }
$t = @(Select-String -Path $err -Pattern '"Loading Screen Thread"')
if ($t.Count -ge 2) { "loading screen: {0:F1} s (from {1:F1} s to {2:F1} s)" -f ((& $stamp $t[1]) - (& $stamp $t[0])), (& $stamp $t[0]), (& $stamp $t[1]) }
else { "loading screen: not finished within $Seconds s ($($t.Count) marker lines)" }
$menu = Select-String -Path $err -Pattern 'rsx: flip (\d+) ' | Where-Object { [int]$_.Matches[0].Groups[1].Value -ge 150 } | Select-Object -First 1
if ($menu) { "first menu: flip $($menu.Matches[0].Groups[1].Value) at {0:F1} s" -f (& $stamp $menu) }
"flip watchdog stalls: $(@(Select-String -Path $err -Pattern 'flip watchdog').Count); errors: $(@(Select-String -Path $err -Pattern '\[error\]|\[fatal\]').Count)"
if ($t.Count -ge 2) {
    $t1 = & $stamp $t[1]
    "in the level (flips / s, draws, frame ms median / p95):"
    Select-String -Path $err -Pattern 'rsx: flip \d+ .*?([\d.]+) flips/s, ([\d.]+) draws/frame, frame ms median ([\d.]+) / p90 [\d.]+ / p95 ([\d.]+)' |
        Where-Object { (& $stamp $_) -gt $t1 + 5 } | ForEach-Object { $g = $_.Matches[0].Groups; "  {0,7:F1} s  {1,5} fps  {2,7} draws  {3} / {4}" -f (& $stamp $_), $g[1].Value, $g[2].Value, $g[3].Value, $g[4].Value }
}
Select-String -Path $err -Pattern 'spu stats' | Select-Object -Last 6 | ForEach-Object { $_.Line.Substring(0, [Math]::Min(100, $_.Line.Length)) }
