# Cross-checks the SPU decoder against GNU objdump on raw SPU code extracted
# from the user's EBOOT.elf (nothing is written outside build\spu-tests).
#   tests\spu\check_decoder.ps1 -Elf gamedata\BCES00001\PS3_GAME\USRDIR\EBOOT.elf
param([string]$Elf, [string]$Toolchain = "C:\spu-toolchain", [string]$Build = "build")
$ErrorActionPreference = "Stop"
$root = Resolve-Path "$PSScriptRoot\..\.."
$out = "$root\$Build\spu-tests"
New-Item -ItemType Directory -Force $out | Out-Null
$f = [IO.File]::ReadAllBytes((Resolve-Path $Elf))
# Regions (file offsets in the data segment at vaddr 0x10050000, file offset 0x7D0000).
$regions = @(@(0x10191A80, 0x2B80, 0xA00), @(0x101064C0, 0x40000, 0x0), @(0x10148600, 0xA5C0, 0x0))
$total = 0; $bad = 0
foreach ($r in $regions) {
    $off = 0x7D0000 + ($r[0] - 0x10050000)
    $bin = "$out\region_$('{0:X8}' -f $r[0]).bin"
    [IO.File]::WriteAllBytes($bin, $f[$off..($off + $r[1] - 1)])
    $ours = & "$root\$Build\rfom-spu-run.exe" $bin --disasm-raw $r[2]
    $gnu = & "$Toolchain\bin\spu-elf-objdump.exe" -D -b binary -m spu --adjust-vma=$($r[2]) $bin
    $gmap = @{}
    foreach ($l in $gnu) { if ($l -match '^\s*([0-9a-f]+):\s+(?:[0-9a-f]{2} ){4}\s*(\S+)') { $gmap[[Convert]::ToUInt32($matches[1], 16)] = $matches[2] } }
    foreach ($l in $ours) {
        if ($l -notmatch '^([0-9A-F]{5}): ([0-9A-F]{8})  (\S+)') { continue }
        $a = [Convert]::ToUInt32($matches[1], 16); $word = $matches[2]; $mn = $matches[3] -replace '_$', ''
        $g = $gmap[$a]
        if (-not $g) { continue }
        # objdump spells the interrupt-enable/disable (e/d) and channel-sync (c) flag bits as suffixes
        if ($g -match '^(bi|bisl|biz|binz|bihz|bihnz|iret|bisled)[ed]$') { $g = $g.Substring(0, $g.Length - 1) }
        if ($g -eq 'syncc') { $g = 'sync' }
        $total++
        if ($mn -eq '.long') { if ($g -ne '.long') { $bad++; if ($bad -le 20) { "  $('{0:X5}' -f $a) $word ours=(invalid) gnu=$g" } }; continue }
        if ($g -ne $mn) { $bad++; if ($bad -le 20) { "  $('{0:X5}' -f $a) $word ours=$mn gnu=$g" } }
    }
}
"compared $total instructions, $bad mnemonic mismatches"
