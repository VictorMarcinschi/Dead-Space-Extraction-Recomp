<#
Builds the install-ready package: package\Heavenly Sword\ (and package\HeavenlySword-setup.zip) in the
project folder, from the committed source tree (git archive HEAD): setup.cmd, the runtime, the tools
and their data files (addresses and hashes only), with INSTALL.txt at the top. No game data, nothing
generated, no build output, not CLAUDE.md (the developers' project memory). Commit first: what is not
committed is not packaged. Taken over from Resistance 2's make_package.ps1, plus a check that refuses
the package if anything that could hold game data got into it.
The package is for the owner's own use and for people with their own disc: never published online.

  powershell -ExecutionPolicy Bypass -File tools\installer\make_package.ps1
#>
$ErrorActionPreference = 'Stop'
$Repo = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
Set-Location $Repo
$git = (Get-Command git -ErrorAction SilentlyContinue).Source
if (-not $git) { $git = 'C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\TeamFoundation\Team Explorer\Git\cmd\git.exe' }
if (-not (Test-Path $git)) { throw 'git not found' }
$dirty = & $git status --porcelain --untracked-files=no
if ($dirty) { Write-Host "note: uncommitted changes are not packaged:`n$($dirty -join "`n")" -ForegroundColor Yellow }
$rev = (& $git rev-parse --short HEAD).Trim()

$out = Join-Path $Repo 'package'
$dir = Join-Path $out 'Heavenly Sword'
$zip = Join-Path $out 'HeavenlySword-setup.zip'
New-Item -ItemType Directory -Force $out | Out-Null
if (Test-Path $dir) { Remove-Item -Recurse -Force $dir }  # (only the package's own folder)
$tmp = Join-Path $out 'source.zip'
& $git archive --format=zip -o $tmp HEAD
if ($LASTEXITCODE -ne 0) { throw 'git archive failed' }
Expand-Archive -LiteralPath $tmp -DestinationPath $dir
Remove-Item $tmp
foreach ($p in @('CLAUDE.md', 'tools\installer\make_package.ps1')) { Remove-Item -LiteralPath (Join-Path $dir $p) -ErrorAction SilentlyContinue }
Move-Item -LiteralPath (Join-Path $dir 'tools\installer\INSTALL.txt') -Destination (Join-Path $dir 'INSTALL.txt')
Set-Content -LiteralPath (Join-Path $dir 'VERSION.txt') -Value "Heavenly Sword for Windows, source revision $rev, packaged $(Get-Date -Format yyyy-MM-dd)" -Encoding ASCII

# Nothing from the disc, no keys, nothing made from the user's files: refuse the package otherwise.
# (git-ignored folders never reach git archive; this catches a file committed by mistake)
$bad = foreach ($f in Get-ChildItem -LiteralPath $dir -Recurse -File) {
    $rel = $f.FullName.Substring($dir.Length + 1)
    $parts = $rel -split '\\'
    if ($parts.Count -gt 1 -and $parts[0] -match '^(gamedata|userdata.*|generated.*|build|build_.*|package)$') { $rel; continue }  # (folders only: build_game.cmd is ours)
    if ($f.Extension -match '^\.(elf|self|sprx|prx|psarc|wad|sho|bik|pam|at3|clump_ps3|anim_ps3|rfc|dkey|iso|pup|pkg|sfo|sfb|edat|rap)$') { $rel; continue }
    # (the disc's art and icons too: the start screen and the shortcuts take them from the user's disc at setup, as R2)
    if ($f.Name -match '^(EBOOT\.BIN|PARAM\.SFO|ICON0\.PNG|PIC\d\.PNG)$' -or $f.Extension -eq '.ico') { $rel; continue }
    if ($f.Length -gt 50MB) { $rel }
}
if ($bad) {
    Remove-Item -Recurse -Force $dir
    throw "the package would contain files that may hold game data or keys; nothing was packaged:`n  $(@($bad) -join "`n  ")"
}
if (Test-Path $zip) { Remove-Item $zip }
Compress-Archive -Path $dir -DestinationPath $zip
$files = @(Get-ChildItem -LiteralPath $dir -Recurse -File)
Write-Host ("package: {0} ({1} files, {2:N1} MB), {3} ({4:N1} MB), revision {5}" -f $dir, $files.Count, (($files | Measure-Object Length -Sum).Sum / 1MB), $zip, ((Get-Item $zip).Length / 1MB), $rev) -ForegroundColor Green
