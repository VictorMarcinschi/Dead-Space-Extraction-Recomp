<#
The compiler for a PC without Visual Studio: launcher\dse_main.cpp runs this once the player has accepted Microsoft's licenses.

Fetches the files of toolchain.txt from Microsoft's servers into one folder of the game: clang-cl, lld, CMake, Ninja, the C++
library and the Windows SDK. Nothing is installed in Windows and no administrator rights are needed. The packages are zips, and
only the parts with the needed files are fetched. Every file is checked against its SHA-256 before it is kept.
Prints "progress <0-1> <text>" lines; when it fails, the last line is the reason. complete.txt is written last.
#>
param([Parameter(Mandatory)][string]$Folder)
$ErrorActionPreference = 'Stop'
[Console]::OutputEncoding = New-Object Text.UTF8Encoding $false
[Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12
$ToolchainList = Join-Path $PSScriptRoot 'toolchain.txt'
$stamp = Join-Path $Folder 'complete.txt'

# Bytes <from> to <from + count - 1> of a file on the server, or $null when this try failed.
function Read-Part([string]$Url, [long]$From, [int]$Count) {
    $response = $null
    try {
        $request = [Net.HttpWebRequest]::Create($Url)
        $request.Timeout = $request.ReadWriteTimeout = 60000
        $request.AddRange($From, $From + $Count - 1)
        $response = $request.GetResponse()
        if ([int]$response.StatusCode -ne 206) { throw 'the server sent the whole file' }
        $data = New-Object byte[] $Count
        $stream = $response.GetResponseStream()
        $have = 0
        while ($have -lt $Count) {
            $n = $stream.Read($data, $have, $Count - $have)
            if ($n -le 0) { throw 'the connection ended early' }
            $have += $n
        }
        return , $data
    } catch {
        $script:ToolchainError = $_.Exception.GetBaseException().Message
        return $null
    } finally { if ($response) { $response.Close() } }
}

try {
[void][IO.Directory]::CreateDirectory($Folder)
if (Test-Path -LiteralPath $stamp) { Remove-Item -LiteralPath $stamp }
# neighbours in a package are fetched together, up to 8 MB at a time
$parts = New-Object Collections.Generic.List[object]
$url = $part = $null
$total = 0L
foreach ($l in [IO.File]::ReadAllLines($ToolchainList)) {
    if ($l.StartsWith('#') -or $l.StartsWith("msc-version`t")) { continue }
    $f = $l.Split("`t")
    if ($f[0] -eq 'package') { $url = $f[3]; $part = $null; continue }
    $at = [long]$f[0]; $span = [int]$f[1]
    if (-not $part -or $at -gt $part.end + 32KB -or $at + $span - $part.at -gt 8MB) {
        $part = [pscustomobject]@{ url = $url; at = $at; end = $at; files = New-Object Collections.Generic.List[object] }
        $parts.Add($part)
    }
    $part.files.Add($f)
    $part.end = $at + $span
}
foreach ($p in $parts) { $total += $p.end - $p.at }
$sha = [Security.Cryptography.SHA256]::Create()
$done = 0L
foreach ($p in $parts) {
    [Console]::WriteLine([string]::Format([Globalization.CultureInfo]::InvariantCulture, 'progress {0:0.000} Downloading the compiler from Microsoft ({1:0} of {2:0} MB)', $done / $total, $done / 1e6, $total / 1e6))
    # what an interrupted set-up already fetched stays
    $missing = $false
    foreach ($f in $p.files) {
        $i = New-Object IO.FileInfo (Join-Path $Folder $f[6])
        if (-not $i.Exists -or $i.Length -ne [long]$f[3]) { $missing = $true; break }
        $s = $i.OpenRead()
        try { $hash = [BitConverter]::ToString($sha.ComputeHash($s)) } finally { $s.Close() }
        if ($hash.Replace('-', '') -ne $f[5]) { $missing = $true; break }
    }
    if ($missing) {
        $data = $null
        foreach ($wait in 0, 2, 5, 15) {
            if ($wait) { Start-Sleep -Seconds $wait }
            $data = Read-Part $p.url $p.at ([int]($p.end - $p.at))
            if ($data) { break }
        }
        if (-not $data) { throw "The compiler could not be downloaded from Microsoft ($script:ToolchainError). Check the internet connection, then start the setup again: it goes on where it stopped." }
        foreach ($f in $p.files) {
            $o = [int]([long]$f[0] - $p.at)
            if ([BitConverter]::ToUInt32($data, $o) -ne 0x04034b50) { throw "Microsoft's package has changed: $($f[6]) is not where it was. A newer release of the game may know the new one; installing Visual Studio works too." }
            $o += 30 + [BitConverter]::ToUInt16($data, $o + 26) + [BitConverter]::ToUInt16($data, $o + 28)
            $full = New-Object byte[] ([int]$f[3])
            $in = New-Object IO.MemoryStream $data, $o, ([int]$f[2])
            if ($f[4] -eq '8') { $in = New-Object IO.Compression.DeflateStream $in, ([IO.Compression.CompressionMode]::Decompress) }
            $have = 0
            while ($have -lt $full.Length) {
                $n = $in.Read($full, $have, $full.Length - $have)
                if ($n -le 0) { break }
                $have += $n
            }
            $in.Dispose()
            if ([BitConverter]::ToString($sha.ComputeHash($full)).Replace('-', '') -ne $f[5]) { throw "$($f[6]) arrived damaged from Microsoft's server. Start the setup again." }
            $to = Join-Path $Folder $f[6]
            [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($to))
            [IO.File]::WriteAllBytes($to, $full)
        }
    }
    $done += $p.end - $p.at
}
[IO.File]::WriteAllText($stamp, (Get-FileHash -LiteralPath $ToolchainList -Algorithm SHA1).Hash.ToLowerInvariant())
} catch {
    [Console]::WriteLine($_.Exception.GetBaseException().Message)
    exit 1
}
