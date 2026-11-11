# Sums a run's shader-compile skips from its log (RFOM_LOG_TIME=1, e.g. tools\load_time.ps1): the renderer's
# 150-frame lines "skipped <n> x waiting for a shader compile" and "compile waits: vertex a (b queued), fragment
# c (d queued), pipeline e (f queued)" (waits = draws left out, queued = compiles started by a draw), split at the
# level start (the "Loading Screen Thread" exit), plus the precompile's and the program pack's own lines.
# Used to compare a run with and without the startup precompile of the program pack (RFOM_RSX_PACK).
#   tools\skip_counts.ps1 userdata\<tag>.err.log
param([Parameter(Mandatory = $true)][string]$Log)
$stamp = { param($l) [double]($l.Line.Trim().Split(' ')[0]) }
$t = @(Select-String -Path $Log -Pattern '"Loading Screen Thread" exited')
$level = if ($t.Count) { & $stamp $t[0] } else { [double]::MaxValue }
$sum = @{ menus = @(0, 0, 0, 0, 0, 0, 0, 0); level = @(0, 0, 0, 0, 0, 0, 0, 0) }
$frames = @{ menus = 0; level = 0 }
foreach ($l in Select-String -Path $Log -Pattern 'skipped (\d+) x waiting for a shader compile|compile waits: vertex (\d+) \((\d+) queued\), fragment (\d+) \((\d+) queued\), pipeline (\d+) \((\d+) queued\)|renderer: frame \d+: \d+ draws drawn, (\d+) skipped') {
    $part = if ((& $stamp $l) -gt $level) { 'level' } else { 'menus' }
    $g = $l.Matches[0].Groups
    if ($g[1].Success) { $sum[$part][0] += [int]$g[1].Value }
    elseif ($g[2].Success) { for ($k = 0; $k -lt 6; $k++) { $sum[$part][1 + $k] += [int]$g[2 + $k].Value } }
    else { $frames[$part] += 150; if ([int]$g[8].Value -gt 0) { $sum[$part][7]++ } }
}
foreach ($part in 'menus', 'level') {
    $s = $sum[$part]
    "{0,-6} ({1,5} frames): {2,6} draws skipped for a compile; waits vertex {3} ({4} queued), fragment {5} ({6} queued), pipeline {7} ({8} queued)" -f `
        $part, $frames[$part], $s[0], $s[1], $s[2], $s[3], $s[4], $s[5], $s[6]
}
if ($t.Count) { "level start at {0:F1} s" -f $level } else { 'the level did not start in this log' }
Select-String -Path $Log -Pattern 'renderer: precompile: |renderer: program pack[ :]|renderer: static set: ' |
    Where-Object { $_.Line -notmatch 'built at first use \(fp32' } | Select-Object -Last 8 | ForEach-Object { $_.Line.Trim() }
"shaders built at first use, logged: $(@(Select-String -Path $Log -Pattern 'program pack: fragment program .* built at first use').Count)"
