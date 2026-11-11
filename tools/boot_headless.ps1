# Boots the recompiled game headless and muted for a bounded time, at BelowNormal priority, and
# prints a summary of the log (test-run safety rules in CLAUDE.md). Logs: userdata\boot_<tag>*.log
#   tools\boot_headless.ps1 [-Seconds 60] [-Tag boot] [-ExtraArgs @('--trace-ring')] [-User <dir>] [-Exe build\rfom.exe]
# (-User: a separate user folder, e.g. a copy of the owner's saves, so the run cannot touch them)
param([int]$Seconds = 60, [string]$Tag = 'boot', [string[]]$ExtraArgs = @(), [string]$User = 'userdata', [string]$Title = 'NPEB00347',
      [string]$Exe = 'build\rfom.exe')
$root = Split-Path $PSScriptRoot -Parent
Set-Location $root
New-Item -ItemType Directory -Force userdata | Out-Null
$env:RFOM_MUTE = '1'
$out = "userdata\$Tag.log"; $err = "userdata\$Tag.err.log"
$args = @('--elf', "gamedata\$Title\PS3_GAME\USRDIR\EBOOT.elf", '--game', "gamedata\$Title", '--user', $User, '--headless') + $ExtraArgs
$p = Start-Process -FilePath (Join-Path $root $Exe) -ArgumentList $args -NoNewWindow -PassThru -RedirectStandardOutput $out -RedirectStandardError $err
$p.PriorityClass = 'BelowNormal'
if (-not $p.WaitForExit($Seconds * 1000)) { Stop-Process -Id $p.Id -Force; "killed after $Seconds s" } else { "exited with code $($p.ExitCode)" }
"--- stdout ($((Get-Content $out | Measure-Object -Line).Lines) lines), tail:"
Get-Content $out -Tail 15
"--- warnings / errors / fatal:"
Select-String -Path $err -Pattern '\[warn\]|\[error\]|\[fatal\]' | Select-Object -First 40 | ForEach-Object { $_.Line }
"--- last 25 log lines:"
Get-Content $err -Tail 25
