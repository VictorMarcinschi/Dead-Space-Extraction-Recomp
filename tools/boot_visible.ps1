# Boots the recompiled game in a window (with sound; -Mute for silence) for a bounded time at BelowNormal priority, for runs
# the owner watches; prints a summary of the log like boot_headless.ps1. Logs: userdata\<tag>*.log
#   tools\boot_visible.ps1 [-Seconds 420] [-Tag boot] [-ExtraArgs @('--rsx-capture','gamedata\captures\auto')]
# Closing the window ends the run early (`window closed: exiting`); F12 captures a frame when
# --rsx-capture <dir> is given.
param([int]$Seconds = 420, [string]$Tag = 'boot', [string[]]$ExtraArgs = @(), [switch]$Mute, [string]$Title = 'NPEB00347')
$root = Split-Path $PSScriptRoot -Parent
Set-Location $root
New-Item -ItemType Directory -Force userdata | Out-Null
# Visible runs are attended (the owner plays them): sound on unless -Mute (headless runs stay muted).
if ($Mute) { $env:RFOM_MUTE = '1' } else { Remove-Item Env:RFOM_MUTE -ErrorAction SilentlyContinue }
# The log names the source of every button edge ("pad log:" lines: gamepad, a key of the focused window, a script), so
# an input nobody remembers making can be looked up afterwards.
if (-not $env:RFOM_PAD_LOG) { $env:RFOM_PAD_LOG = '1' }
$out = "userdata\$Tag.log"; $err = "userdata\$Tag.err.log"
$args = @('--elf', "gamedata\$Title\PS3_GAME\USRDIR\EBOOT.elf", '--game', "gamedata\$Title", '--user', 'userdata') + $ExtraArgs
$p = Start-Process -FilePath "$root\build\rfom.exe" -ArgumentList $args -PassThru -RedirectStandardOutput $out -RedirectStandardError $err
$p.PriorityClass = 'BelowNormal'
if (-not $p.WaitForExit($Seconds * 1000)) { Stop-Process -Id $p.Id -Force; "killed after $Seconds s" } else { "exited with code $($p.ExitCode)" }
"--- stdout ($((Get-Content $out | Measure-Object -Line).Lines) lines), tail:"
Get-Content $out -Tail 15
"--- warnings / errors / fatal:"
Select-String -Path $err -Pattern '\[warn\]|\[error\]|\[fatal\]' | Select-Object -First 40 | ForEach-Object { $_.Line }
"--- last 25 log lines:"
Get-Content $err -Tail 25
