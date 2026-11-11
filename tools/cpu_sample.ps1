# Samples the system CPU load and the game's CPU use (cores) every 5 s while an rfom process runs, and every 30 s
# the game's top threads by CPU time. Lines: time, run tag (the newest autoplay run folder), system %, game cores,
# python cores. The 2026-11-06 morning showed the Desktop Window Manager taking a whole core and slowing every run
# (BOOT 2026-11-06): the system % minus the game's cores is what else the machine is doing.
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\cpu_sample.ps1 [-out <log>]
param([string]$out = "D:\projects\Heavenly Sword Recomp\gamedata\autoplay\cpu_sample.log")
$prevCpu = @{}; $n = 0
while ($true) {
    $procs = Get-Process | Where-Object { $_.ProcessName -like "rfom*" }
    if ($procs) {
        $tag = (Get-ChildItem "D:\projects\Heavenly Sword Recomp\gamedata\autoplay" -Directory | Sort-Object LastWriteTime -Descending | Select-Object -First 1).Name
        $total = (Get-Counter '\Processor(_Total)\% Processor Time' -ErrorAction SilentlyContinue).CounterSamples[0].CookedValue
        $py = (Get-Process python -ErrorAction SilentlyContinue | Measure-Object CPU -Sum).Sum
        foreach ($p in $procs) {
            $cpu = $p.TotalProcessorTime.TotalSeconds
            $t = Get-Date
            $cores = ""
            if ($prevCpu.ContainsKey($p.Id)) { $d = $t - $prevCpu[$p.Id].t; if ($d.TotalSeconds -gt 0) { $cores = [math]::Round(($cpu - $prevCpu[$p.Id].c) / $d.TotalSeconds, 2) } }
            $prevCpu[$p.Id] = @{ c = $cpu; t = $t }
            $pyc = ""
            if ($prevCpu.ContainsKey("py")) { $d = $t - $prevCpu["py"].t; if ($d.TotalSeconds -gt 0 -and $py -ne $null) { $pyc = [math]::Round(($py - $prevCpu["py"].c) / $d.TotalSeconds, 2) } }
            $prevCpu["py"] = @{ c = $py; t = $t }
            Add-Content $out ("{0:HH:mm:ss} {1} pid {2} total {3:N1}% game {4} cores python {5} cores" -f $t, $tag, $p.Id, $total, $cores, $pyc)
            if (($n % 6) -eq 0) {
                $top = $p.Threads | Sort-Object { $_.TotalProcessorTime.TotalSeconds } -Descending | Select-Object -First 14 | ForEach-Object { "{0}:{1:N1}" -f $_.Id, $_.TotalProcessorTime.TotalSeconds }
                Add-Content $out ("  threads(id:cpu s) " + ($top -join " "))
            }
        }
        $n++
    }
    Start-Sleep 5
}
