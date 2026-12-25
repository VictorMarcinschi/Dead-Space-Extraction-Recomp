<#
Setup for Heavenly Sword (BCES00078): from your own disc (ISO / extracted folder / drive) + your disc
key + the RPCS3-decrypted executable to a playable game, all built on this PC (docs/PACKAGING.md).
Nothing from the disc is part of this project: the setup extracts, recompiles and builds locally.
Taken over from Resistance 2's setup (its tools\installer\setup.ps1, from FoM's), with a computer
check, a step plan, longer guidance at every step that needs the user, and a log.

  setup.cmd                                   (asks for what it needs)
  setup.cmd -Iso D:\rips\BCES00078.iso -Key D:\rips\BCES00078.dkey
  setup.cmd -GameFolder E:\dumps\BCES00078    (already extracted)
  setup.cmd -Drive E -Key <file or 32 hex digits>   (raw read from the Blu-ray drive: run elevated)

Options: -UserDir userdata  -BuildDir build  -Jobs <n> (parallel compiles; default from the memory)
  -NoShortcut  -NonInteractive (fail instead of asking)  -SkipBuild (reuse an existing build)  -NoPrecompile
Every step is idempotent: run it again after fixing whatever it stopped at; finished steps are skipped.
#>
param(
    [string]$Iso = '', [string]$GameFolder = '', [string]$Drive = '', [string]$Key = '',
    [string]$UserDir = 'userdata', [string]$BuildDir = 'build', [int]$Jobs = 0,
    [switch]$NoShortcut, [switch]$NonInteractive, [switch]$SkipBuild, [switch]$NoPrecompile
)
$ErrorActionPreference = 'Stop'
$Repo = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
Set-Location $Repo
$Expected = Join-Path $PSScriptRoot 'expected_BCES00078.txt'
$Gamedata = Join-Path $Repo 'gamedata'
$TitleId = 'BCES00078'
$Steps = 8

New-Item -ItemType Directory -Force $Gamedata | Out-Null
$LogFile = Join-Path $Gamedata ("setup_{0}.log" -f (Get-Date -Format 'yyyyMMdd_HHmmss'))
try { Start-Transcript -Path $LogFile -Append | Out-Null } catch {}

function Say([string]$m) { Write-Host $m }
function Note([string]$m) { Write-Host $m -ForegroundColor Gray }
function Todo([string]$m) { Write-Host $m -ForegroundColor Yellow }
function Step([int]$n, [string]$title, [string]$what) {
    Write-Host ''
    Write-Host ("== Step {0}/{1}: {2}" -f $n, $Steps, $title) -ForegroundColor Cyan
    if ($what) { Note $what }
}
function Fail([string]$m) {
    Write-Host ''
    Write-Host "SETUP STOPPED: $m" -ForegroundColor Red
    Write-Host ''
    Write-Host 'Nothing is lost: fix the problem above and run setup.cmd again. Finished steps are skipped.' -ForegroundColor Yellow
    Write-Host "The full setup log is in $LogFile"
    try { Stop-Transcript | Out-Null } catch {}
    exit 1
}
function Ask([string]$q) {
    if ($NonInteractive) { Fail "$q (not given; -NonInteractive)" }
    return (Read-Host $q).Trim().Trim('"')
}
function Confirm([string]$q) {
    if ($NonInteractive) { return $true }
    return (Read-Host "$q [Y/n]").Trim() -notmatch '^[nN]'
}
function Abs([string]$p) { if ([IO.Path]::IsPathRooted($p)) { $p } else { Join-Path $Repo $p } }

# --- hashes and CPU features ------------------------------------------------------------------------
Add-Type -TypeDefinition @'
using System.Runtime.InteropServices;
public static class RfomHash {
    public static string Fnv1a64(string path) {
        ulong h = 0xcbf29ce484222325UL;
        using (var f = System.IO.File.OpenRead(path)) {
            var buf = new byte[1 << 20]; int n;
            while ((n = f.Read(buf, 0, buf.Length)) > 0)
                for (int i = 0; i < n; i++) { h ^= buf[i]; h *= 0x100000001b3UL; }
        }
        return h.ToString("X16");
    }
    [DllImport("kernel32.dll")] public static extern bool IsProcessorFeaturePresent(uint feature);
}
'@
function Get-Sha256([string]$p) { (Get-FileHash -LiteralPath $p -Algorithm SHA256).Hash }

$exp = @{ elf = @(); need = @(); tree = $null }
foreach ($line in Get-Content $Expected) {
    if ($line -match '^\s*#' -or -not $line.Trim()) { continue }
    $w = $line -split '\s+'
    switch ($w[0]) {
        'title' { $TitleId = $w[1] }
        'elf'   { $exp.elf += [pscustomobject]@{ path = $w[1]; size = [int64]$w[2]; fnv = $w[3]; sha = $w[4] } }
        'need'  { $exp.need += $w[1] }
        'tree'  { $exp.tree = [pscustomobject]@{ files = [int]$w[1]; bytes = [int64]$w[2]; sha = $w[3] } }
    }
}

# --- Visual Studio (clang-cl, CMake, Ninja) -------------------------------------------------------
function Find-VS {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    $why = @"
What to do:
  1. Download Visual Studio 2022 or newer, Community edition is enough: https://visualstudio.microsoft.com/
  2. In the Visual Studio Installer choose the workload "Desktop development with C++".
  3. Under "Individual components" also tick "C++ Clang tools for Windows" and
     "C++ CMake tools for Windows" (search for "Clang" and "CMake").
  4. Install (about 10 GB), then run setup.cmd again.
If Visual Studio is installed already: Visual Studio Installer > Modify, and add the missing parts.
"@
    if (-not (Test-Path $vswhere)) { Fail "Visual Studio was not found.`n$why" }
    $inst = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if (-not $inst) { Fail "Visual Studio is installed, but without the C++ tools.`n$why" }
    $inst = @($inst)[0]
    $vcvars = Join-Path $inst 'VC\Auxiliary\Build\vcvars64.bat'
    $clang = Join-Path $inst 'VC\Tools\Llvm\x64\bin\clang-cl.exe'
    if (-not (Test-Path $vcvars)) { Fail "vcvars64.bat is missing in $inst.`n$why" }
    if (-not (Test-Path $clang)) { Fail "clang-cl is missing in $inst (the component ""C++ Clang tools for Windows"").`n$why" }
    $cm = Get-ChildItem (Join-Path $inst 'Common7\IDE\CommonExtensions\Microsoft\CMake') -Recurse -Filter cmake.exe -ErrorAction SilentlyContinue | Select-Object -First 1
    $nj = Get-ChildItem (Join-Path $inst 'Common7\IDE\CommonExtensions\Microsoft\CMake') -Recurse -Filter ninja.exe -ErrorAction SilentlyContinue | Select-Object -First 1
    if (-not $cm -or -not $nj) { Fail "CMake / Ninja are missing in $inst (the component ""C++ CMake tools for Windows"").`n$why" }
    Say "Visual Studio found: $inst (clang-cl, CMake and Ninja present)"
    return $vcvars
}

# runs a command line inside the VS x64 environment; returns the exit code (output shown)
function Invoke-VS([string]$cmdline) {
    $tmp = Join-Path $env:TEMP "rfom_setup_$PID.cmd"
    @(
        '@echo off',
        "set ""PATH=${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer;%PATH%""",
        "call ""$script:VcVars"" >nul",
        "cd /d ""$Repo""",
        $cmdline,
        'exit /b %ERRORLEVEL%'
    ) | Set-Content -Path $tmp -Encoding ASCII
    & cmd.exe /c "`"$tmp`"" | Out-Host  # shown, not returned
    $rc = $LASTEXITCODE
    Remove-Item $tmp -ErrorAction SilentlyContinue
    return $rc
}

function Build-Targets([string[]]$targets, [string[]]$defs) {
    $d = ($defs | ForEach-Object { "`"-D$_`"" }) -join ' '
    if ((Invoke-VS "cmake -S . -B `"$BuildDir`" -G Ninja -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl -DCMAKE_BUILD_TYPE=Release $d") -ne 0) { Fail "CMake configure failed (see the messages above)" }
    if ((Invoke-VS "cmake --build `"$BuildDir`" -j $script:Jobs --target $($targets -join ' ')") -ne 0) {
        Fail "building $($targets -join ', ') failed (see the messages above). If the compiler ran out of memory, run setup.cmd -Jobs $([Math]::Max(1, [int]($script:Jobs / 2)))"
    }
}

# --- game files --------------------------------------------------------------------------------------
# every file under $root except PS3_UPDATE/ and *.elf: count, bytes, listing hash (see expected file)
function Get-Tree([string]$root) {
    $root = (Resolve-Path -LiteralPath $root).Path.TrimEnd('\')
    $files = Get-ChildItem -LiteralPath $root -Recurse -File -Force | Where-Object { $_.Extension -ne '.elf' } |
        ForEach-Object { [pscustomobject]@{ p = $_.FullName.Substring($root.Length + 1).Replace('\', '/'); s = $_.Length } } |
        Where-Object { $_.p -notlike 'PS3_UPDATE/*' } | Sort-Object { $_.p.ToUpperInvariant() }
    $text = ($files | ForEach-Object { "$($_.p.ToUpperInvariant())`t$($_.s)`n" }) -join ''
    $sha = [Security.Cryptography.SHA256]::Create()
    $h = [BitConverter]::ToString($sha.ComputeHash([Text.Encoding]::UTF8.GetBytes($text))).Replace('-', '')
    return [pscustomobject]@{ files = @($files).Count; bytes = [int64](($files | Measure-Object s -Sum).Sum); sha = $h; list = $files }
}

function Test-GameTree([string]$root, [object[]]$discList) {
    $missing = @($exp.need | Where-Object { -not (Test-Path -LiteralPath (Join-Path $root $_)) })
    if ($missing) { Fail "game files are missing in ${root}:`n  $($missing -join "`n  ")`nExtract the whole disc again." }
    Say 'checking the game files (names and sizes of all of them) ...'
    $t = Get-Tree $root
    if ($t.sha -eq $exp.tree.sha) { Say "game files: $($t.files) files, $([math]::Round($t.bytes / 1GB, 2)) GB - complete, Heavenly Sword $TitleId v1.00"; return }
    $msg = "the game files in $root are not the complete $TitleId v1.00 disc: $($t.files) files / $($t.bytes) bytes, expected $($exp.tree.files) / $($exp.tree.bytes)."
    if ($discList) {  # names from the user's own disc: say exactly what differs
        $have = @{}; foreach ($f in $t.list) { $have[$f.p.ToUpperInvariant()] = $f.s }
        $diff = foreach ($e in $discList) {
            $k = $e.p.ToUpperInvariant()
            if ($k -like 'PS3_UPDATE/*') { continue }
            if (-not $have.ContainsKey($k)) { "missing: $($e.p)" } elseif ($have[$k] -ne $e.s) { "wrong size: $($e.p) ($($have[$k]) bytes, disc $($e.s))" }
        }
        if ($diff) { $msg += "`n  " + (@($diff | Select-Object -First 40) -join "`n  ") }
    }
    Fail "$msg`nExtract the disc again. Only the European disc BCES00078, version 01.00, is supported (other regions and versions have different code)."
}

function Get-DiscList([string]$src, [string]$key) {
    $out = & $script:DiscDec --iso $src --dkey $key --list 2>&1
    if ($LASTEXITCODE -ne 0) { Fail "rfom-discdec could not read the disc: $($out -join ' ')" }
    foreach ($l in $out) { if ("$l" -match '^\s{2}(\S.*[^/])\s+(\d+)$') { [pscustomobject]@{ p = $Matches[1].TrimStart('/'); s = [int64]$Matches[2] } } }
}

function Free-GB([string]$path) {
    try { $d = (Get-Item -LiteralPath $path).PSDrive; return [math]::Round($d.Free / 1GB, 1) } catch { return -1 }
}

# =====================================================================================================
Write-Host 'Heavenly Sword for Windows - setup' -ForegroundColor Green
Say "Project folder: $Repo"
Say 'Everything is built on this PC from your own game files; nothing is downloaded or uploaded.'
Say "Setup log: $LogFile"
Say ''
Say 'The setup goes through these steps (finished ones are skipped when you run it again):'
Say '  1  check this computer                      (seconds)'
Say '  2  check Visual Studio, build the tools     (a few minutes)'
Say '  3  your game files: extract and verify      (10-30 minutes from an ISO; seconds for a folder)'
Say '  4  decrypt the executable with RPCS3        (YOU do this, the setup explains how; 2 minutes)'
Say '  5  recompile the game code                  (5-15 minutes)'
Say '  6  build the game                           (20-60 minutes, depending on the CPU)'
Say '  7  PC settings and shaders                  (a few minutes)'
Say '  8  shortcuts'
Say ''
Say 'Before you start, have ready:'
Say '  - Visual Studio 2022 or newer with the C++ and Clang tools (step 2 says what exactly)'
Say '  - your Heavenly Sword disc (European, BCES00078, version 01.00) as an ISO image + its disc key, or an extracted copy'
Say '  - RPCS3 with the PS3 firmware installed (https://rpcs3.net), for step 4'

Step 1 'Checking this computer' 'Windows 64-bit, a CPU with AVX2, enough memory and disk space, a DirectX 12 graphics card.'
if (-not [Environment]::Is64BitOperatingSystem) { Fail 'Windows is 32-bit. The game needs 64-bit Windows 10 or 11.' }
$os = (Get-CimInstance Win32_OperatingSystem)
Say "Windows: $($os.Caption) ($($os.Version))"
$cpu = (Get-CimInstance Win32_Processor | Select-Object -First 1)
$avx2 = [RfomHash]::IsProcessorFeaturePresent(40)  # PF_AVX2_INSTRUCTIONS_AVAILABLE
Say "CPU: $($cpu.Name.Trim()), $($cpu.NumberOfLogicalProcessors) threads, AVX2 $(if ($avx2) { 'yes' } else { 'NO' })"
if (-not $avx2) { Fail 'this CPU has no AVX2. The game is built for AVX2 + FMA3 CPUs (Intel Haswell / AMD Zen, 2013 and newer).' }
$ramGB = [math]::Round((Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory / 1GB)
Say "Memory: $ramGB GB"
if ($ramGB -lt 12) { Todo "  Only $ramGB GB of memory: building the game needs about 4 GB per parallel compile; the setup compiles one or two at a time (slow but safe)." }
if ($Jobs -le 0) { $Jobs = [Math]::Max(1, [Math]::Min([int]$cpu.NumberOfLogicalProcessors, [int][Math]::Floor($ramGB / 4))) }
$script:Jobs = $Jobs
Say "Parallel compiles: $Jobs (-Jobs <n> changes it)"
$gpus = @(Get-CimInstance Win32_VideoController | Where-Object { $_.Name } | ForEach-Object { $_.Name.Trim() })
Say "Graphics: $($gpus -join ', ')"
Note '  (The game needs a DirectX 12 card; 60 fps at 4K needs a fast one. Resolution and frame rate can be changed any time with F10.)'
$haveGame = (Test-Path (Join-Path $Gamedata "$TitleId\PS3_GAME")) -or ($GameFolder -and (Test-Path -LiteralPath (Join-Path $GameFolder 'PS3_GAME')))
$haveBuild = Test-Path (Join-Path (Abs $BuildDir) 'rfom.exe')
$needGB = 5 + $(if ($haveGame) { 0 } else { 24 }) + $(if ($haveBuild) { 0 } else { 4 })
$free = Free-GB $Repo
Say "Free disk space on this drive: $free GB (still needed: about $needGB GB$(if (-not $haveGame) { ', plus the ISO itself if it is on this drive' }))"
if ($free -ge 0 -and $free -lt $needGB) {
    Todo "  Probably not enough space: the extracted game is 24 GB, the recompiled code and the build about 4 GB, the game's caches about 3 GB."
    if (-not (Confirm 'Continue anyway?')) { Fail 'not enough disk space: free some space or move this folder to a larger drive' }
}

Step 2 'Visual Studio and the setup tools' 'The game is compiled on this PC with Visual Studio''s clang-cl. This builds the disc reader and the two recompilers.'
$script:VcVars = Find-VS
$BuildDir = $BuildDir.TrimEnd('\')
$tools = @('rfom-discdec', 'rfom-recomp', 'rfom-spurecomp')
if (-not $SkipBuild) { Build-Targets $tools @() }
$script:DiscDec = Join-Path (Abs $BuildDir) 'rfom-discdec.exe'
foreach ($t in $tools) { if (-not (Test-Path (Join-Path (Abs $BuildDir) "$t.exe"))) { Fail "$t.exe was not built in $BuildDir" } }
Say 'tools ready'

Step 3 'Your game files' 'Your disc is read and decrypted with your disc key, then every file is checked against the European disc version 01.00.'
$discList = $null
if (-not $Iso -and -not $GameFolder -and -not $Drive) {
    $default = Join-Path $Gamedata $TitleId
    if (Test-Path (Join-Path $default 'PS3_GAME')) { $GameFolder = $default; Say "using the game files already in $default" }
    else {
        Say 'Where is your copy of the game?'
        Say '  1  a raw ISO image of your disc (made with a Blu-ray drive that can read PS3 discs, e.g. ImgBurn'
        Say '     "Create image file from disc"), plus the disc key (a .dkey file or 32 hex digits)'
        Say '  2  a folder with the already extracted (decrypted) disc: the folder that holds PS3_GAME'
        Say '  3  the disc in your Blu-ray drive (only if this window was started with "Run as administrator")'
        switch (Ask 'Choose 1, 2 or 3') {
            '1' { $Iso = Ask 'Path of the ISO file (you can drag the file into this window)' }
            '2' { $GameFolder = Ask 'Path of the folder that contains PS3_GAME' }
            '3' { $Drive = Ask 'Drive letter of the Blu-ray drive (e.g. E)' }
            default { Fail 'no game source chosen' }
        }
    }
}
if ($Iso -or $Drive) {
    $src = if ($Drive) { '\\.\' + $Drive.TrimEnd(':', '\') + ':' } else { (Resolve-Path -LiteralPath $Iso).Path }
    if (-not $Key) {
        $dk = Join-Path $Gamedata "$TitleId.dkey"
        if (Test-Path $dk) { $Key = $dk }
        else {
            Say 'The disc key decrypts your disc. It is not part of this project: you need your own disc''s key,'
            Say 'as a .dkey file (from the tool you dumped the disc with) or as its 32 hexadecimal digits.'
            $Key = Ask 'Path of the .dkey file, or the 32 hex digits'
        }
    }
    if ($Key -match '^[0-9A-Fa-f]{32}$') {  # kept with the user's data only (gamedata\ is never shared)
        $dk = Join-Path $Gamedata "$TitleId.dkey"
        Set-Content -Path $dk -Value $Key -Encoding ASCII
        $Key = $dk
    }
    if (-not (Test-Path -LiteralPath $Key)) { Fail "key file $Key not found" }
    Say 'checking the disc with your key ...'
    & $script:DiscDec --iso $src --dkey $Key --check
    if ($LASTEXITCODE -ne 0) { Fail 'the key does not decrypt this disc: the wrong key, or the file is not a raw (unmodified) image of the disc' }
    $discList = @(Get-DiscList $src $Key)
    $GameFolder = Join-Path $Gamedata $TitleId
    $have = (Test-Path (Join-Path $GameFolder 'PS3_GAME')) -and ((Get-Tree $GameFolder).sha -eq $exp.tree.sha)
    if ($have) { Say "already extracted: $GameFolder" }
    else {
        Say "extracting to $GameFolder (24 GB; 10-30 minutes) ..."
        & $script:DiscDec --iso $src --dkey $Key --extract $GameFolder
        if ($LASTEXITCODE -ne 0) { Fail 'extraction failed (see the messages above); check the free disk space' }
    }
}
if (-not (Test-Path -LiteralPath $GameFolder)) { Fail "the folder $GameFolder does not exist" }
$GameFolder = (Resolve-Path -LiteralPath $GameFolder).Path.TrimEnd('\')
$sfo = Join-Path $GameFolder 'PS3_GAME\PARAM.SFO'
if (-not (Test-Path $sfo)) { Fail "$GameFolder has no PS3_GAME\PARAM.SFO: it is not an extracted PS3 disc (choose the folder that holds PS3_GAME)" }
if (-not ([Text.Encoding]::ASCII.GetString([IO.File]::ReadAllBytes($sfo)) -match $TitleId)) { Fail "$GameFolder is not $TitleId (Heavenly Sword, Europe). Other regions and versions are not supported." }
Test-GameTree $GameFolder $discList

Step 4 'The game executable, decrypted with RPCS3' 'PS3 programs are encrypted. This project contains no keys, so you decrypt the executable yourself with RPCS3, once.'
$usr = Join-Path $GameFolder 'PS3_GAME\USRDIR'
$elfPath = Join-Path $GameFolder $exp.elf[0].path
while (-not (Test-Path $elfPath)) {
    Todo 'Please do this now (about 2 minutes):'
    Todo '  1. Install RPCS3 from https://rpcs3.net (unpack it anywhere) and start rpcs3.exe.'
    Todo '  2. Install the PS3 firmware in RPCS3: File > Install Firmware, and choose PS3UPDAT.PUP'
    Todo '     (download it from Sony: https://www.playstation.com/en-gb/support/hardware/ps3/system-software/).'
    Todo '  3. In RPCS3: Utilities > Decrypt PS3 Binaries, and select this file:'
    Todo "       $usr\EBOOT.BIN"
    Todo '     RPCS3 writes EBOOT.elf next to it (the only program of the disc).'
    if ($NonInteractive) { Fail "the decrypted executable is missing: $elfPath" }
    try { Start-Process explorer.exe -ArgumentList "/select,`"$usr\EBOOT.BIN`"" } catch {}  # (opens the folder at the file)
    $a = Ask 'Press Enter when RPCS3 has written EBOOT.elf (or type the path of an EBOOT.elf saved somewhere else)'
    if ($a -and (Test-Path -LiteralPath $a)) { Copy-Item -LiteralPath $a -Destination $elfPath; Say "copied $a to $elfPath" }
    elseif (-not (Test-Path $elfPath)) { Todo "EBOOT.elf is not there yet: $elfPath" }
}
foreach ($e in $exp.elf) {
    $p = Join-Path $GameFolder $e.path
    $len = (Get-Item -LiteralPath $p).Length
    $sha = Get-Sha256 $p
    if ($len -ne $e.size -or $sha -ne $e.sha) {
        Fail "$p is not the expected executable ($len bytes, SHA-256 $sha; expected $($e.size) bytes, $($e.sha)). Delete it and decrypt PS3_GAME\USRDIR\EBOOT.BIN from the disc again with RPCS3 (not a file from a game update)."
    }
    if ([RfomHash]::Fnv1a64($p) -ne $e.fnv) { Fail "${p}: FNV-1a mismatch (unexpected)" }
    Say "$(Split-Path $p -Leaf): verified"
}

Step 5 'Recompiling the game code' 'The PS3 program (PowerPC) and its SPU programs are translated to C++ on this PC (5-15 minutes).'
$recomp = Join-Path (Abs $BuildDir) 'rfom-recomp.exe'
$spurecomp = Join-Path (Abs $BuildDir) 'rfom-spurecomp.exe'
# SPU job code: the committed list rebuilds every image from EBOOT.elf (the embedded SPU ELFs, the
# streamed job images by their place in the executable, the policy module with our two patched words),
# plus the native kernels of tools\spurecomp\native_BCES00078.txt. No survey dumps are needed.
$spuArgs = @('--elf', "$usr\EBOOT.elf", '--images', 'tools\spurecomp\images_BCES00078.txt', '--natives', 'tools\spurecomp\native_BCES00078.txt', '--out', 'generated_spu')
foreach ($d in @(Get-ChildItem -LiteralPath $Gamedata -Directory -Filter 'spu_survey*' -ErrorAction SilentlyContinue)) { $spuArgs += @('--image-dir', $d.FullName) }
$recompJobs = @(
    @{ exe = $recomp; args = @('--elf', "$usr\EBOOT.elf", '--out', 'generated', '--config', 'tools\recomp\hooks_BCES00078.txt'); what = 'game program (EBOOT.elf)'; out = 'generated' },
    @{ exe = $spurecomp; args = $spuArgs; what = 'SPU programs'; out = 'generated_spu' }
)
foreach ($j in $recompJobs) {
    Say "recompiling the $($j.what) ..."
    $t0 = Get-Date
    & $j.exe @($j.args)
    if ($LASTEXITCODE -ne 0) { Fail "recompiling the $($j.what) failed (see the messages above)" }
    Say ("  done in {0:N0} s ({1} files)" -f ((Get-Date) - $t0).TotalSeconds, @(Get-ChildItem (Join-Path $Repo $j.out) -Filter *.cpp).Count)
}

Step 6 'Building the game' "The recompiled code is compiled into rfom.exe: the longest step (20-60 minutes; $Jobs at a time). The PC stays usable, but slower."
$defs = @("RFOM_GENERATED_DIR=$Repo\generated", "RFOM_SPU_GENERATED_DIR=$Repo\generated_spu")
if (-not $SkipBuild) {
    $t0 = Get-Date
    Build-Targets @('rfom') $defs
    Say ("built in {0:N0} minutes" -f ((Get-Date) - $t0).TotalMinutes)
}
$Exe = Join-Path (Abs $BuildDir) 'rfom.exe'
if (-not (Test-Path $Exe)) { Fail "the game executable was not built in $BuildDir" }
Say "game: $Exe"

Step 7 'PC settings and shaders' 'Your settings file, then the game''s shaders compiled once so that play does not stutter on them.'
$User = Abs $UserDir
New-Item -ItemType Directory -Force $User | Out-Null
$ini = Join-Path $User 'settings.ini'
if (Test-Path $ini) { Say "keeping your $ini" }
else {
    $h = 0
    try { $h = [int](@(Get-CimInstance Win32_VideoController | ForEach-Object CurrentVerticalResolution | Where-Object { $_ }) | Measure-Object -Maximum).Maximum } catch {}
    $scale = if ($h -ge 2160) { 3 } elseif ($h -ge 1440) { 2 } else { 1 }
    # (the 60 fps set of 2026-11-06, docs/BOOT_BCES00078.md: six SPU workers, wake on sync, the job
    # manager's claim-ahead fix; 4x MSAA instead of the game's 2x2 supersampling at 4K)
    @(
        '# Heavenly Sword (rfom) settings. KEY=value, one per line; the keys are the RFOM_* switches',
        '# without the prefix. An RFOM_* variable in the environment wins.',
        '# Edited by the F10 settings overlay; most settings apply at the next start. Written by the setup.',
        'FPS=60',
        'SPURS_SPUS=6',
        'SPURS_WAKE_ON_SYNC=1',
        'HS_CLAIM_AHEAD=0',
        "RES_SCALE=$scale",
        "MSAA=$(if ($scale -ge 3) { 4 } else { 0 })",
        'FULLSCREEN=1',
        'ANISO=16'
    ) | Set-Content -Path $ini -Encoding ASCII
    Say "wrote ${ini}: 60 fps with the SPU performance options, resolution x$scale (your display has $h lines)$(if ($scale -ge 3) { ', 4x MSAA' }), fullscreen, 16x texture filtering"
    Note '  (F10 in the game changes these and everything else.)'
}
# the startup shader screen's art (runtime rsx_present_d3d12.cpp, as R2): your disc's key art and emblem,
# copied into your user folder (never part of the package)
$art = Join-Path $User 'art'
New-Item -ItemType Directory -Force $art | Out-Null
foreach ($n in 'PIC1.PNG', 'ICON0.PNG') {
    $from = Join-Path $GameFolder "PS3_GAME\$n"
    if (Test-Path $from) { Copy-Item -LiteralPath $from -Destination (Join-Path $art $n) -Force }
}
if (Test-Path (Join-Path $art 'PIC1.PNG')) { Say "start screen art: $art (from your disc)" }
if ($NoPrecompile) { Say 'shader precompile skipped (-NoPrecompile): the game does it at its first start' }
else {
    # The shader map (tools\installer\shadermap.ps1, docs/PACKAGING.md): which shader programs the game
    # uses, where each lies on your disc and how it is drawn - no game bytes. Read from your EBOOT.elf
    # and level packs into your pipeline inventory, so that the precompile builds every shader and
    # pipeline state now instead of during play (an inventory you already have is kept and extended).
    $map = Join-Path $PSScriptRoot 'shadermap_BCES00078.smap'
    if (Test-Path $map) {
        Say 'reading the game''s shaders from your disc (shader map) ...'
        & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot 'shadermap.ps1') apply -Map $map -Game $GameFolder -Out (Join-Path $User 'shadercache\pipelines.bin')
        if ($LASTEXITCODE -ne 0) { Todo 'the shader map could not be applied (see above); the game compiles those shaders during play instead' }
    }
    # (the game's own startup step, here without a window: every program of the executable and
    # whatever the inventory holds, compiled and cached; afterwards a start takes ~1 s for it)
    Say 'compiling the game''s shaders and pipeline states (a few minutes, once) ...'
    $env:RFOM_PRECOMPILE = 'exit'
    $log = Join-Path $User 'setup_precompile.log'
    $p = Start-Process -FilePath $Exe -ArgumentList @('--elf', "`"$usr\EBOOT.elf`"", '--game', "`"$GameFolder`"", '--user', "`"$User`"", '--headless') `
        -NoNewWindow -Wait -PassThru -RedirectStandardOutput "$log.out" -RedirectStandardError $log
    Remove-Item Env:RFOM_PRECOMPILE -ErrorAction SilentlyContinue
    Select-String -Path $log -Pattern 'precompile' | Select-Object -Last 3 | ForEach-Object { Say "  $($_.Line)" }
    if ($p.ExitCode -ne 0) { Todo "the precompile ended with code $($p.ExitCode) (see $log); the game precompiles at its first start instead" }
}

Step 8 'Shortcuts' 'A "Heavenly Sword" shortcut on the desktop and in the Start menu, and play.cmd in this folder.'
$runArgs = "--elf `"$usr\EBOOT.elf`" --game `"$GameFolder`" --user `"$User`""
@('@echo off', 'rem Starts Heavenly Sword (written by setup.cmd).', "start """" ""$Exe"" $runArgs") | Set-Content -Path (Join-Path $Repo 'play.cmd') -Encoding ASCII
Say "play.cmd: $(Join-Path $Repo 'play.cmd')"
# the shortcut's icon, from your disc's PS3_GAME\ICON0.PNG (kept in gamedata\ with your files)
$icon = Join-Path $Gamedata 'heavenlysword.ico'
$png = Join-Path $GameFolder 'PS3_GAME\ICON0.PNG'
if (-not (Test-Path $icon) -and (Test-Path $png)) {
    try {
        Add-Type -AssemblyName System.Drawing
        $src = [System.Drawing.Image]::FromFile($png)
        $bmp = New-Object System.Drawing.Bitmap 256, 256
        $g = [System.Drawing.Graphics]::FromImage($bmp)
        $g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
        $f = [Math]::Min(256.0 / $src.Width, 256.0 / $src.Height)
        $w = [int]($src.Width * $f); $hh = [int]($src.Height * $f)
        $g.DrawImage($src, [int]((256 - $w) / 2), [int]((256 - $hh) / 2), $w, $hh)
        $g.Dispose(); $src.Dispose()
        $ms = New-Object IO.MemoryStream
        $bmp.Save($ms, [System.Drawing.Imaging.ImageFormat]::Png); $bmp.Dispose()
        $data = $ms.ToArray()
        $out = New-Object IO.MemoryStream
        $bw = New-Object IO.BinaryWriter $out
        $bw.Write([uint16]0); $bw.Write([uint16]1); $bw.Write([uint16]1)                    # ICONDIR: one image
        $bw.Write([byte]0); $bw.Write([byte]0); $bw.Write([byte]0); $bw.Write([byte]0)     # 256 x 256, no palette
        $bw.Write([uint16]1); $bw.Write([uint16]32); $bw.Write([uint32]$data.Length); $bw.Write([uint32]22)
        $bw.Write($data); $bw.Flush()
        [IO.File]::WriteAllBytes($icon, $out.ToArray())
    } catch { Note "no shortcut icon ($($_.Exception.Message))" }
}
if (-not $NoShortcut) {
    $ws = New-Object -ComObject WScript.Shell
    foreach ($dir in @([Environment]::GetFolderPath('Desktop'), [Environment]::GetFolderPath('Programs'))) {
        $lnk = $ws.CreateShortcut((Join-Path $dir 'Heavenly Sword.lnk'))
        $lnk.TargetPath = $Exe
        $lnk.Arguments = $runArgs
        $lnk.WorkingDirectory = $Repo
        $lnk.Description = 'Heavenly Sword (static recompilation, built from your own game files)'
        if (Test-Path $icon) { $lnk.IconLocation = "$icon,0" }
        $lnk.Save()
        Say "shortcut: $($lnk.FullName)"
    }
}

Write-Host ''
Write-Host 'Setup complete. Heavenly Sword is ready.' -ForegroundColor Green
Say 'Start it with the "Heavenly Sword" shortcut (or play.cmd in this folder).'
Say '  - The first start shows the game''s autosave notice (confirm with cross / Enter); the game then runs as on the PS3.'
Say '  - F10: settings overlay (resolution, frame rate, anti-aliasing, the SPU performance options ... and Exit to desktop).'
Say '  - F11 or Alt+Enter: window / fullscreen.   F1: control map.   F2: free the mouse pointer.'
Say '  - Play with a gamepad (Xbox or PlayStation). The keyboard drives the menus and movement only;'
Say "    the keys are listed in INSTALL.txt and can be changed in $User\keybindings.txt (written at the first start)."
Say "Your saves and settings are in $User; your game files in $Gamedata. Never share these two folders."
try { Stop-Transcript | Out-Null } catch {}
exit 0
