# Fetches the ffmpeg build the cockpit's live video uses (video.py) into tools\autoplay\bin\ffmpeg.exe: BtbN's
# FFmpeg-Builds n8.1 GPL static build for win64 (NVENC + libx264), checked against the release's checksum.
# The binary is not in git (165 MB, GPL). Run:  powershell -ExecutionPolicy Bypass -File tools\autoplay\get_ffmpeg.ps1
$ErrorActionPreference = "Stop"
$name = "ffmpeg-n8.1-latest-win64-gpl-8.1.zip"
$base = "https://github.com/BtbN/FFmpeg-Builds/releases/download/latest"
$bin = Join-Path $PSScriptRoot "bin"
$tmp = Join-Path $env:TEMP "cockpit_ffmpeg"
New-Item -ItemType Directory -Force $bin, $tmp | Out-Null
$zip = Join-Path $tmp $name
Write-Host "downloading $name ..."
Invoke-WebRequest "$base/$name" -OutFile $zip -UseBasicParsing
$sums = (Invoke-WebRequest "$base/checksums.sha256" -UseBasicParsing).Content -split "`n"
$want = ($sums | Where-Object { $_ -match [regex]::Escape($name) } | Select-Object -First 1) -split "\s+" | Select-Object -First 1
$got = (Get-FileHash $zip -Algorithm SHA256).Hash.ToLower()
if (-not $want -or $got -ne $want.ToLower()) { throw "checksum mismatch for ${name}: got $got, release says $want" }
Add-Type -AssemblyName System.IO.Compression.FileSystem
$z = [System.IO.Compression.ZipFile]::OpenRead($zip)
try {
    foreach ($e in $z.Entries) {
        if ($e.FullName -like "*/bin/ffmpeg.exe") { [System.IO.Compression.ZipFileExtensions]::ExtractToFile($e, (Join-Path $bin "ffmpeg.exe"), $true) }
        if ($e.FullName -like "*/LICENSE.txt") { [System.IO.Compression.ZipFileExtensions]::ExtractToFile($e, (Join-Path $bin "ffmpeg_LICENSE.txt"), $true) }
    }
} finally { $z.Dispose() }
Remove-Item -Recurse -Force $tmp
& (Join-Path $bin "ffmpeg.exe") -hide_banner -version | Select-Object -First 1
