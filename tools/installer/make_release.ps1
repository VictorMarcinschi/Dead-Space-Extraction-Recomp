<#
Builds the release zip: package\DeadSpaceExtraction-v<version>-Windows-x64.zip, from the committed files (HEAD).

  powershell -ExecutionPolicy Bypass -File tools\installer\make_release.ps1 -Version 0.1.0

At the top of the zip: DeadSpaceExtraction.exe (no game code; launcher\dse_main.cpp), recomplauncher.json,
README.md, the licenses and VERSION.txt. src\ holds the source the program builds the game from on the player's
PC. No game data, no keys, nothing made from the player's files: the script refuses the zip otherwise.
#>
param([Parameter(Mandatory)][ValidatePattern('^\d+\.\d+\.\d+$')][string]$Version)
$ErrorActionPreference = 'Stop'
$Repo = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
Set-Location $Repo
$rev = (git rev-parse --short HEAD).Trim()
$name = "DeadSpaceExtraction-v$Version-Windows-x64"
$out = Join-Path $Repo 'package'
$dir = Join-Path $out $name
$zip = Join-Path $out "$name.zip"
$tmp = Join-Path $out 'release_build'
New-Item -ItemType Directory -Force $out | Out-Null
foreach ($p in $dir, $zip, $tmp) { if (Test-Path -LiteralPath $p) { Remove-Item -LiteralPath $p -Recurse -Force } }
New-Item -ItemType Directory -Force $tmp, "$dir\src" | Out-Null

# the committed source, minus what the build does not need
git archive --format=zip -o "$tmp\head.zip" HEAD
if ($LASTEXITCODE) { throw 'git archive failed' }
Add-Type -AssemblyName System.IO.Compression.FileSystem
[IO.Compression.ZipFile]::ExtractToDirectory("$tmp\head.zip", "$tmp\head")
$exclude = '^docs/', '^[^/]+\.cmd$', '^\.git', '^recomplauncher\.json$', '^tools/(installer|ghidra|autoplay|shots|discovery|prompts|swf|psarc|elf)/', '^tools/[^/]+$'
$root = (Resolve-Path "$tmp\head").Path
$hashes = foreach ($f in Get-ChildItem -LiteralPath $root -Recurse -File -Force | Sort-Object FullName) {
    $rel = $f.FullName.Substring($root.Length + 1) -replace '\\', '/'
    if ($exclude | Where-Object { $rel -match $_ }) { continue }
    $dst = Join-Path "$dir\src" ($rel -replace '/', '\')
    New-Item -ItemType Directory -Force (Split-Path -Parent $dst) | Out-Null
    Copy-Item -LiteralPath $f.FullName -Destination $dst
    # README and notices do not change what is built
    if ($rel -notmatch '\.md$') { "$rel $((Get-FileHash -LiteralPath $f.FullName -Algorithm SHA256).Hash)" }
}
# The build version: changes only when a source file does, so other releases do not build the game again.
$sha = [Security.Cryptography.SHA256]::Create()
$id = -join ($sha.ComputeHash([Text.Encoding]::UTF8.GetBytes(($hashes -join "`n"))) | ForEach-Object { $_.ToString('x2') })
[IO.File]::WriteAllText("$dir\src\build_version.txt", "$($id.Substring(0, 16))`n")

# DeadSpaceExtraction.exe, from the same committed source
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw 'Visual Studio with the C++ tools was not found' }
$build = @"
@echo off
set "PATH=${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer;%PATH%"
call "$vs\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cmake -S "$root" -B "$tmp\build" -G Ninja -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl -DCMAKE_BUILD_TYPE=Release || exit /b 1
cmake --build "$tmp\build" -j 3 --target dse-launcher rfom_runtime || exit /b 1
"@
[IO.File]::WriteAllText("$tmp\build.cmd", ($build -replace "`r?`n", "`r`n"), [Text.Encoding]::ASCII)
& cmd.exe /d /c "$tmp\build.cmd" | Out-File -Encoding utf8 "$out\release_build.log"
if ($LASTEXITCODE) { throw "building DeadSpaceExtraction.exe failed, see $out\release_build.log" }
Copy-Item -LiteralPath "$tmp\build\DeadSpaceExtraction.exe" -Destination $dir
# our own ray tracing shaders, compiled: the compiler the setup downloads has no dxc
$shaders = @(Get-ChildItem -Path "$tmp\build\shaders\*_cs.h")
if ($shaders.Count -ne 4) { throw 'the compiled ray tracing shaders are missing (dxc not found?)' }
New-Item -ItemType Directory -Force "$dir\src\runtime\shaders\prebuilt" | Out-Null
$shaders | Copy-Item -Destination "$dir\src\runtime\shaders\prebuilt"
foreach ($f in 'recomplauncher.json', 'README.md', 'LICENSE', 'THIRD_PARTY_NOTICES.md') { Copy-Item -LiteralPath "$root\$f" -Destination $dir }
[IO.File]::WriteAllText("$dir\VERSION.txt", "Dead Space Extraction Recomp v$Version (source revision $rev)`r`n")
Remove-Item -LiteralPath $tmp -Recurse -Force

# Nothing from the disc, no keys, nothing made from the player's files.
$bad = foreach ($f in Get-ChildItem -LiteralPath $dir -Recurse -File -Force) {
    $rel = $f.FullName.Substring($dir.Length + 1)
    if ($rel -match '(^|\\)(gamedata|userdata|generated[^\\]*|recompdata|captures)\\') { $rel; continue }
    if ($f.Extension -match '^\.(elf|self|sprx|prx|psarc|bin|dat|pam|at3|rfc|dkey|key|ird|iso|pup|pkg|sfo|sfb|edat|rap|dll|pdb|obj|lib)$') { $rel; continue }
    if ($f.Extension -eq '.exe' -and $rel -ne 'DeadSpaceExtraction.exe') { $rel; continue }
    if ($f.Length -gt 20MB) { $rel; continue }
    $head = New-Object byte[] 4
    $s = [IO.File]::OpenRead($f.FullName); [void]$s.Read($head, 0, 4); $s.Dispose()
    if (($head[0] -eq 0x7F -and $head[1] -eq 0x45 -and $head[2] -eq 0x4C) -or ($head[0] -eq 0x53 -and $head[1] -eq 0x43 -and $head[2] -eq 0x45 -and $head[3] -eq 0)) { $rel }
}
if ($bad) { throw "the release would contain files that may hold game data or keys:`n  $(@($bad) -join "`n  ")" }

[IO.Compression.ZipFile]::CreateFromDirectory($dir, $zip, [IO.Compression.CompressionLevel]::Optimal, $false)
$n = @(Get-ChildItem -LiteralPath $dir -Recurse -File -Force).Count
Write-Host ("{0}: {1} files, {2:N1} MB, source revision {3}, build version {4}" -f $zip, $n, ((Get-Item $zip).Length / 1MB), $rev, $id.Substring(0, 16))
