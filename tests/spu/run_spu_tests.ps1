# SPU interpreter differential tests (Windows).
# Builds each test for the SPU (spu-elf-gcc) and natively (clang-cl), runs the SPU
# build on rfom-spu-run and compares the outputs word by word.
#   tests\spu\run_spu_tests.ps1 [-Toolchain C:\spu-toolchain] [-Build build] [-Only name] [-Recompiled]
# -Recompiled: recompiles all test programs with rfom-spurecomp into one generated set, builds
# rfom-spu-run-rc with it and runs the tests on the recompiled code instead of the interpreter.
param([string]$Toolchain = "C:\spu-toolchain", [string]$Build = "build", [string]$Only = "", [switch]$Recompiled)
# Native tools write progress to stderr; with "Stop", PowerShell 5.1 would treat that as an error.
$ErrorActionPreference = "Continue"
$root = Resolve-Path "$PSScriptRoot\..\.."
$src = "$root\tests\spu"
$out = "$root\$Build\spu-tests"
New-Item -ItemType Directory -Force $out | Out-Null
$gcc = "$Toolchain\bin\spu-elf-gcc.exe"
$runner = "$root\$Build\rfom-spu-run.exe"
if (-not (Test-Path $gcc)) { throw "spu-elf-gcc not found at $gcc" }
if (-not (Test-Path $runner)) { throw "rfom-spu-run not built ($runner)" }
$vs = "C:\Program Files\Microsoft Visual Studio\18\Community"
$env:PATH = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer;$env:PATH"

# test name -> native floating-point mode
$tests = [ordered]@{ integer = ""; memory = ""; float = "FP_MODE_RZ"; double = ""; vector = "FP_MODE_RZ"; mfc = "" }
$failed = 0
# -mno-branch-hints: GCC 9 can place hints beyond the assembler's relocation range (hints
# have no semantics, so the tests lose nothing)
foreach ($t in $tests.Keys) {
    & $gcc -O2 -ffp-contract=off -mno-branch-hints -ffreestanding -nostdlib -nostartfiles -o "$out\$t.elf" "$src\crt0.S" "$src\$t.c" -lgcc
    if ($LASTEXITCODE) { Write-Host "FAIL $t (spu build)"; $failed++ }
}
if ($Recompiled) {
    # All programs in one set: they occupy the same LS addresses, so dispatch has to pick each
    # program's own code by its bytes.
    $gen = "$out\generated"
    $spuArgs = foreach ($t in $tests.Keys) { '--spu-elf'; "$out\$t.elf" }
    & "$root\$Build\rfom-spurecomp.exe" @spuArgs --out $gen
    if ($LASTEXITCODE) { throw "rfom-spurecomp failed" }
    $cfg = cmd /c "`"$vs\VC\Auxiliary\Build\vcvars64.bat`" >nul && cmake -S `"$root`" -B `"$root\$Build`" `"-DRFOM_SPU_TEST_GENERATED_DIR=$gen`" >nul && cmake --build `"$root\$Build`" --target rfom-spu-run-rc" 2>&1
    if ($LASTEXITCODE) { $cfg | Select-Object -Last 30; throw "building rfom-spu-run-rc failed" }
    $runner = "$root\$Build\rfom-spu-run-rc.exe"
}
foreach ($t in $tests.Keys) {
    if ($Only -and $t -ne $Only) { continue }
    $elf = "$out\$t.elf"; $exe = "$out\$t-native.exe"
    if (-not (Test-Path $elf)) { continue }
    $def = if ($tests[$t]) { "/D$($tests[$t])" } else { "" }
    cmd /c "`"$vs\VC\Auxiliary\Build\vcvars64.bat`" >nul && clang-cl /nologo /O2 /fp:strict $def `"$src\$t.c`" `"$src\native_main.c`" /Fe`"$exe`" /Fo`"$out\\`"" | Out-Null
    if ($LASTEXITCODE) { Write-Host "FAIL $t (native build)"; $failed++; continue }
    $spu = & $runner $elf --out 0x30000 --mem 0x10000000 0x10000 2>"$out\$t.spu.err"
    $nat = & $exe
    if ($LASTEXITCODE) { Write-Host "FAIL $t (native run)"; $failed++; continue }
    if (-not $spu) { Write-Host "FAIL $t (spu run): $(Get-Content "$out\$t.spu.err" -Raw)"; $failed++; continue }
    $diff = 0; $first = @()
    $n = [Math]::Max($spu.Count, $nat.Count)
    for ($i = 0; $i -lt $n; $i++) {
        if ($spu[$i] -ne $nat[$i]) { $diff++; if ($first.Count -lt 8) { $first += "  line $i : spu $($spu[$i])  native $($nat[$i])" } }
    }
    $insns = (Get-Content "$out\$t.spu.err" | Select-String '^\d+ instructions|interpreted\)').Line -join ' '
    if ($diff) { Write-Host "FAIL $t : $diff of $n lines differ ($insns)"; $first | ForEach-Object { Write-Host $_ }; $failed++ }
    else { Write-Host "ok   $t : $($n - 1) words match ($insns)" }
}
# Raw SPU + problem-state MMIO (host test driving an SPU program through 32-bit MMIO accesses)
if (-not $Only -or $Only -eq "raw") {
    $raw = "$root\$Build\rfom-rawspu-test.exe"
    & $gcc -O2 -mno-branch-hints -ffreestanding -nostdlib -nostartfiles -o "$out\raw_spu.elf" "$src\raw_crt0.S" "$src\raw_spu.c" -lgcc
    if ($LASTEXITCODE) { Write-Host "FAIL raw (spu build)"; $failed++ }
    elseif (-not (Test-Path $raw)) { Write-Host "FAIL raw (rfom-rawspu-test not built)"; $failed++ }
    else {
        $res = & $raw "$out\raw_spu.elf" 2>"$out\raw.err"
        $res | Where-Object { $_ -match '^FAIL' } | ForEach-Object { Write-Host "  $_" }
        if ($LASTEXITCODE) { Write-Host "FAIL raw : $(($res | Select-Object -Last 1))"; $failed++ }
        else { Write-Host "ok   raw : $(($res | Where-Object { $_ -match '^ok' }).Count) checks" }
    }
}
if ($failed) { Write-Host "$failed test(s) failed"; exit 1 }
Write-Host "all SPU tests passed"
