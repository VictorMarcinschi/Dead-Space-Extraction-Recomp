# run60.ps1 -Tag <tag> [-AB 'NAME[,NAME]'] [-Period ms] [-Env @{NAME='v'}] [-Trace <n>] [-TraceSecs s] [-LevelSeconds n] [-Fps 60]
# One headless 60 fps measurement run of the first level (tools/load_time.ps1 with RFOM_FPS, the pacing log, sleep and
# SPURS statistics), then tools/pacing_summary.sh for the opening and, with -AB (opt-in switches that alternate inside
# the run, RFOM_AB), tools/ab_summary.py for all frames and for 1,500-2,000 draws. -Trace n: an RFOM_SYNC_TRACE window
# of -TraceSecs seconds from the n-th user command on (userdata/<tag>.trace.txt, for tools/frame_trace.py).
# Runs from build/rfom_fps.exe (copy build/rfom.exe there first, so other sessions' builds are not blocked); prints
# the PC's load before and after: on a saturated PC the numbers are noise (docs/kz2/BOOT_BCES00081.md, 2026-11-11).
param([string]$Tag = 'kz2_f60', [string]$AB = '', [int]$Period = 1000, [hashtable]$Env = @{}, [double]$Trace = 0, [double]$TraceSecs = 2, [int]$LevelSeconds = 20,
      [string]$Fps = '60', [string]$Exe = 'build\rfom_fps.exe', [int]$ProfileInLevel = -1, [int]$ProfileSeconds = 0)
Set-Location (Split-Path $PSScriptRoot -Parent)
if (Get-Process | Where-Object { $_.ProcessName -eq 'rfom_fps' }) { 'rfom_fps.exe is running already: not starting'; exit 2 }
$others = (Get-Process | Where-Object { $_.ProcessName -like 'rfom*' } | ForEach-Object { $_.ProcessName }) -join ', '
if ($others) { "other Killzone 2 runs at the same time: $others" }
$load = [math]::Round((Get-Counter '\Processor(_Total)\% Processor Time' -SampleInterval 2 -MaxSamples 2).CounterSamples[-1].CookedValue)
$noise = (Get-Process | Where-Object { $_.ProcessName -in 'orbit', 'conduit', 'llama-server', 'ninja', 'clang-cl' } | Group-Object ProcessName | ForEach-Object { "$($_.Name) x$($_.Count)" }) -join ', '
"before the run: total CPU $load %; other load: $noise"
$set = @{ RFOM_FPS = $Fps; RFOM_PACING_LOG = "userdata\$Tag.csv"; RFOM_USLEEP_STATS = '1'; RFOM_SPURS_STATS = '1' }
if ($Fps -eq '') { $set.Remove('RFOM_FPS') }
if ($AB) { $set.RFOM_AB = "${AB}:$Period" }
if ($Trace -gt 0) { $set.RFOM_SYNC_TRACE = "0:${TraceSecs}:userdata\$Tag.trace.txt"; $set.RFOM_SYNC_TRACE_TRIGGER = "user:$([int]$Trace)" }  # (-Trace n: at the n-th user command)
foreach ($k in $Env.Keys) { $set[$k] = [string]$Env[$k] }
foreach ($k in $set.Keys) { Set-Item "Env:$k" $set[$k] }
Remove-Item "userdata\$Tag.csv" -ErrorAction SilentlyContinue
$a = @{ Tag = $Tag; Exe = $Exe; LevelSeconds = $LevelSeconds }
if ($ProfileSeconds -gt 0) { $a.ProfileInLevel = $ProfileInLevel; $a.ProfileSeconds = $ProfileSeconds }
& tools\load_time.ps1 @a
foreach ($k in $set.Keys) { Remove-Item "Env:$k" -ErrorAction SilentlyContinue }
$load = [math]::Round((Get-Counter '\Processor(_Total)\% Processor Time' -SampleInterval 2 -MaxSamples 2).CounterSamples[-1].CookedValue)
"after the run: total CPU $load % (without the game)"
& 'C:\Program Files\Git\bin\sh.exe' tools/pacing_summary.sh "userdata/$Tag.csv" 2>$null
if ($AB) { & 'D:\tools\autoplay-venv\Scripts\python.exe' tools\ab_summary.py "userdata\$Tag.csv"; & 'D:\tools\autoplay-venv\Scripts\python.exe' tools\ab_summary.py "userdata\$Tag.csv" 1500 2000 }
Select-String -Path "userdata\$Tag.err.log" -Pattern 'spurs 3005CA80 stats' | Select-Object -Last 1 | ForEach-Object { $_.Line.Substring(0, [Math]::Min(420, $_.Line.Length)) }
