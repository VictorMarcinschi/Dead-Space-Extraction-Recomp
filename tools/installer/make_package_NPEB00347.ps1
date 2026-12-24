<#
Builds the install package for Dead Space Extraction (NPEB00347): package\Dead Space Extraction\ and
package\DeadSpaceExtraction-setup.zip, from the project's tracked files as they are now (uncommitted edits
included), plus install.cmd and INSTALL.txt. Contains no game data, no keys and no built code: install.cmd
turns the user's own game files into the game on the user's PC. Local use only; never published.

  powershell -ExecutionPolicy Bypass -File tools\installer\make_package_NPEB00347.ps1
#>
$ErrorActionPreference = 'Stop'
$Repo = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
Set-Location $Repo
$git = (Get-Command git -ErrorAction SilentlyContinue).Source
if (-not $git) { throw 'git not found' }
$rev = (& $git rev-parse --short HEAD).Trim()

# tracked files, minus what the package must not carry (local working notes, the installer files of another
# title, the development scripts and tools, the Windows build helpers that hold a PC's own paths)
$exclude = @(
    '^CLAUDE\.md$', '^docs/', '^setup\.cmd$', '^build_game\.cmd$', '^build_tools\.cmd$',
    '^tools/installer/', '^tools/(ghidra|autoplay|shots|discovery|prompts|swf)/', '^tools/[^/]+$'
)
$files = @(& $git ls-files) | Where-Object {
    $f = $_
    -not ($exclude | Where-Object { $f -match $_ })
}
$files = @($files) + @()
$extra = @{
    'install.cmd'  = 'tools\installer\install_NPEB00347.cmd'
    'INSTALL.txt'  = 'tools\installer\INSTALL_NPEB00347.txt'
    'uninstall.cmd' = 'tools\installer\uninstall_NPEB00347.cmd'
}

$out = Join-Path $Repo 'package'
$dir = Join-Path $out 'Dead Space Extraction'
$zip = Join-Path $out 'DeadSpaceExtraction-setup.zip'
New-Item -ItemType Directory -Force $out | Out-Null
if (Test-Path $dir) { Remove-Item -Recurse -Force $dir }  # (only the package's own folder)
if (Test-Path $zip) { Remove-Item -Force $zip }

foreach ($rel in $files) {
    $src = Join-Path $Repo ($rel -replace '/', '\')
    $dst = Join-Path $dir ($rel -replace '/', '\')
    if (-not (Test-Path -LiteralPath $src)) { Write-Host "skipped (tracked, but missing in the working tree): $rel" -ForegroundColor Yellow; continue }
    New-Item -ItemType Directory -Force (Split-Path -Parent $dst) | Out-Null
    Copy-Item -LiteralPath $src -Destination $dst
}
foreach ($name in $extra.Keys) {
    $src = Join-Path $Repo $extra[$name]
    $dst = Join-Path $dir $name
    $text = [IO.File]::ReadAllText($src)
    $text = ($text -replace "`r?`n", "`r`n")
    [IO.File]::WriteAllText($dst, $text, [Text.Encoding]::ASCII)
}
[IO.File]::WriteAllText((Join-Path $dir 'VERSION.txt'),
    "Dead Space Extraction (NPEB00347) for Windows, source revision $rev (working tree), packaged $(Get-Date -Format yyyy-MM-dd)`r`n",
    [Text.Encoding]::ASCII)

# Nothing from the disc, no keys, nothing made from the user's files: refuse the package otherwise.
$bad = foreach ($f in Get-ChildItem -LiteralPath $dir -Recurse -File) {
    $rel = $f.FullName.Substring($dir.Length + 1)
    $parts = $rel -split '\\'
    if ($parts.Count -gt 1 -and $parts[0] -match '^(gamedata|userdata.*|generated.*|build.*|package|captures|install_logs)$') { $rel; continue }
    if ($f.Extension -match '^\.(elf|self|sprx|prx|psarc|wad|sho|bik|pam|at3|clump_ps3|anim_ps3|rfc|dkey|iso|pup|pkg|sfo|sfb|edat|rap|dkey|ird)$') { $rel; continue }
    if ($f.Name -match '^(EBOOT\.BIN|PARAM\.SFO|DISC\.SFO|ICON0\.PNG|PIC\d\.PNG|PS3LOGO\.DAT|VALID\.EDAT)$') { $rel; continue }
    if ($f.Length -gt 50MB) { $rel }
}
if ($bad) {
    Remove-Item -Recurse -Force $dir
    throw "the package would contain files that may hold game data or keys; nothing was packaged:`n  $(@($bad) -join "`n  ")"
}

Compress-Archive -Path $dir -DestinationPath $zip
$all = @(Get-ChildItem -LiteralPath $dir -Recurse -File)
Write-Host ("package: {0} ({1} files, {2:N1} MB), {3} ({4:N1} MB), source revision {5}" -f $dir, $all.Count, (($all | Measure-Object Length -Sum).Sum / 1MB), $zip, ((Get-Item $zip).Length / 1MB), $rev) -ForegroundColor Green
