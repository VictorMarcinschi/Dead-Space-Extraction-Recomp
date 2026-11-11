<#
Button prompt packs: draws our own Xbox, PlayStation and keyboard / mouse glyphs (System.Drawing,
nothing from the disc) into the game's button-prompt textures and writes the packs the renderer
loads (rsx_texpack.cpp, RFOM_PROMPTS; the one shown follows the last input device):
  <Out>\xbox\<texture>.png   Xbox / other gamepads
  <Out>\ps\<texture>.png     PlayStation controllers (DualSense / DualShock 4)
  <Out>\kbm\<texture>.png    keyboard + mouse
Which textures and cells: tools\prompts\prompts_<Title>.txt; which glyph replaces which PS3 button
on each device: tools\prompts\layout_<Title>.txt. A texture with texels outside its cells (R2's HUD
atlas: the grenade icon) is only written when its original is found under -Originals (an
RFOM_TEX_DUMP of your own game, e.g. a replay of a capture that shows a prompt); its other texels
are kept, upscaled. Output is user data (gamedata\, never committed).

  powershell -ExecutionPolicy Bypass -File tools\prompts\make_prompts.ps1 [-Title BCES00078]
      [-Out gamedata\prompts] [-Scale 4] [-Originals gamedata\texdump] [-Preview <png>]
#>
param([string]$Title = 'BCES00078', [string]$Out = 'gamedata\prompts', [int]$Scale = 4,
      [string]$Originals = 'gamedata\texdump', [string]$Preview = '')
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing
$root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
function Resolve-Root([string]$p) { if ([IO.Path]::IsPathRooted($p)) { $p } else { Join-Path $root $p } }
$Out = Resolve-Root $Out; $Originals = Resolve-Root $Originals

# --- data files
$textures = @()
foreach ($line in Get-Content (Join-Path $PSScriptRoot "prompts_$Title.txt")) {
  $t = @(($line -replace '#.*$', '').Trim() -split '\s+' | Where-Object { $_ })
  if ($t.Count -eq 0) { continue }
  if ($t[0] -eq 'texture') {
    $textures += [pscustomobject]@{ name = $t[1]; w = [int]$t[2]; h = [int]$t[3]; context = $t[4]; cells = @() }
  } elseif ($t[0] -eq 'cell') {
    $textures[-1].cells += [pscustomobject]@{ button = $t[1]; x = [int]$t[2]; y = [int]$t[3]; w = [int]$t[4]; h = [int]$t[5] }
  }
}
$layout = @{}
foreach ($line in Get-Content (Join-Path $PSScriptRoot "layout_$Title.txt")) {
  $t = @(($line -replace '#.*$', '').Trim() -split '\s+' | Where-Object { $_ })
  if ($t.Count -lt 5) { continue }
  $menu = if ($t[4] -eq '=') { $t[3] } else { $t[4] }
  $layout[$t[0]] = @{ ps = $t[1]; xbox = $t[2]; kbm = $t[3]; kbm_menu = $menu }
}
# the glyph of a PS3 button in a pack and context; '' = keep the game's own
function Get-Spec([string]$pack, [string]$context, [string]$button) {
  if (-not $layout.ContainsKey($button)) { return '' }
  $col = if ($pack -eq 'kbm' -and $context -eq 'menu') { 'kbm_menu' } else { $pack }
  $s = $layout[$button][$col]
  if ($s -eq '-') { '' } else { $s }
}

# --- drawing helpers (sizes relative to the cell box)
function New-Colour([int]$a, [int]$r, [int]$g, [int]$b) { [System.Drawing.Color]::FromArgb($a, $r, $g, $b) }
$cTop = New-Colour 255 66 68 76; $cBottom = New-Colour 255 16 16 20; $cRing = New-Colour 255 168 170 178
$cText = New-Colour 255 246 246 246; $cShine = New-Colour 70 255 255 255; $cAccent = New-Colour 255 255 196 64
$cKeyTop = New-Colour 255 246 246 242; $cKeyBottom = New-Colour 255 200 200 196; $cKeySide = New-Colour 255 132 132 136
$cKeyEdge = New-Colour 255 46 46 50; $cKeyText = New-Colour 255 26 26 30; $cHot = New-Colour 255 236 84 44
$faceColour = @{ A = (New-Colour 255 104 204 72); B = (New-Colour 255 236 72 60); X = (New-Colour 255 72 146 244); Y = (New-Colour 255 250 204 48) }
$psColour = @{ cross = (New-Colour 255 132 172 255); circle = (New-Colour 255 255 98 92); square = (New-Colour 255 236 136 218); triangle = (New-Colour 255 72 214 176) }

function New-Rect([double]$x, [double]$y, [double]$w, [double]$h) { New-Object System.Drawing.RectangleF ([float]$x), ([float]$y), ([float]$w), ([float]$h) }
function New-Point([double]$x, [double]$y) { New-Object System.Drawing.PointF ([float]$x), ([float]$y) }
function Get-Inset([System.Drawing.RectangleF]$r, [double]$k) { New-Rect ($r.X + $k) ($r.Y + $k) ($r.Width - 2 * $k) ($r.Height - 2 * $k) }
function Get-Square([System.Drawing.RectangleF]$r) {
  $s = [Math]::Min($r.Width, $r.Height); New-Rect ($r.X + ($r.Width - $s) / 2) ($r.Y + ($r.Height - $s) / 2) $s $s
}
function Get-Centred([System.Drawing.RectangleF]$r, [double]$w, [double]$h) { New-Rect ($r.X + ($r.Width - $w) / 2) ($r.Y + ($r.Height - $h) / 2) $w $h }
function Get-RoundRect([System.Drawing.RectangleF]$r, [double]$rad) {
  $p = New-Object System.Drawing.Drawing2D.GraphicsPath
  $d = [float][Math]::Max(1, [Math]::Min($rad * 2, [Math]::Min($r.Width, $r.Height)))
  $p.AddArc($r.X, $r.Y, $d, $d, 180, 90); $p.AddArc($r.Right - $d, $r.Y, $d, $d, 270, 90)
  $p.AddArc($r.Right - $d, $r.Bottom - $d, $d, $d, 0, 90); $p.AddArc($r.X, $r.Bottom - $d, $d, $d, 90, 90)
  $p.CloseFigure(); return $p
}
function Get-Gradient([System.Drawing.RectangleF]$r, [System.Drawing.Color]$top, [System.Drawing.Color]$bottom) {
  $rr = New-Rect $r.X ($r.Y - 1) $r.Width ($r.Height + 2)
  New-Object System.Drawing.Drawing2D.LinearGradientBrush $rr, $top, $bottom, ([System.Drawing.Drawing2D.LinearGradientMode]::Vertical)
}
# Fills a path as a dark glossy button: gradient body, light rim, a soft shine on the upper half.
function Add-Body($g, $path, [System.Drawing.RectangleF]$r, [double]$rim) {
  $b = Get-Gradient $r $cTop $cBottom; $g.FillPath($b, $path); $b.Dispose()
  $old = $g.Clip; $g.SetClip($path, [System.Drawing.Drawing2D.CombineMode]::Intersect)
  $s = New-Object System.Drawing.SolidBrush $cShine
  $g.FillEllipse($s, (New-Rect ($r.X - $r.Width * 0.1) ($r.Y - $r.Height * 0.55) ($r.Width * 1.2) ($r.Height * 0.95))); $s.Dispose()
  $g.Clip = $old
  $pen = New-Object System.Drawing.Pen $cRing, ([float][Math]::Max(1, $rim)); $g.DrawPath($pen, $path); $pen.Dispose()
}
# Text centred in r: the largest bold size that fits (fill = share of r's height).
function Write-Label($g, [string]$text, [System.Drawing.RectangleF]$r, [System.Drawing.Color]$colour, [double]$fill = 0.62) {
  $size = [Math]::Max(4, $r.Height * $fill)
  for (;;) {
    $f = New-Object System.Drawing.Font 'Segoe UI', ([float]$size), ([System.Drawing.FontStyle]::Bold), ([System.Drawing.GraphicsUnit]::Pixel)
    $m = $g.MeasureString($text, $f, 10000, [System.Drawing.StringFormat]::GenericTypographic)
    if (($m.Width -le $r.Width * 0.86 -and $m.Height -le $r.Height * 0.95) -or $size -le 4) { break }
    $f.Dispose(); $size *= 0.93
  }
  $sf = New-Object System.Drawing.StringFormat ([System.Drawing.StringFormat]::GenericTypographic)
  $sf.Alignment = 'Center'; $sf.LineAlignment = 'Center'
  $b = New-Object System.Drawing.SolidBrush $colour
  $g.DrawString($text, $f, $b, (New-Rect $r.X ($r.Y + $size * 0.03) $r.Width $r.Height), $sf); $b.Dispose(); $f.Dispose(); $sf.Dispose()
}
function Add-Disc($g, [System.Drawing.RectangleF]$r) {
  $q = Get-Inset (Get-Square $r) ($r.Height * 0.05)
  $p = New-Object System.Drawing.Drawing2D.GraphicsPath; $p.AddEllipse($q)
  Add-Body $g $p $q ($q.Width * 0.055); $p.Dispose()
  return $q
}
function Add-Face($g, $r, [string]$letter) { $q = Add-Disc $g $r; Write-Label $g $letter (Get-Inset $q ($q.Width * 0.08)) $faceColour[$letter] 0.86 }
function Add-PsFace($g, $r, [string]$shape) {
  $q = Add-Disc $g $r
  $pen = New-Object System.Drawing.Pen $psColour[$shape], ([float][Math]::Max(1, $q.Width * 0.075))
  $pen.LineJoin = 'Round'; $pen.StartCap = 'Round'; $pen.EndCap = 'Round'
  $s = Get-Inset $q ($q.Width * 0.3); $cx = $q.X + $q.Width / 2; $cy = $q.Y + $q.Height / 2
  switch ($shape) {
    'cross' { $g.DrawLine($pen, $s.X, $s.Y, $s.Right, $s.Bottom); $g.DrawLine($pen, $s.Right, $s.Y, $s.X, $s.Bottom) }
    'circle' { $g.DrawEllipse($pen, $s) }
    'square' { $k = Get-Inset $s ($s.Width * 0.04); $g.DrawRectangle($pen, $k.X, $k.Y, $k.Width, $k.Height) }
    'triangle' {
      $h = $s.Width * 1.0
      $pts = [System.Drawing.PointF[]]@((New-Point $cx ($cy - $h * 0.56)), (New-Point ($cx + $h * 0.56) ($cy + $h * 0.42)), (New-Point ($cx - $h * 0.56) ($cy + $h * 0.42)))
      $g.DrawPolygon($pen, $pts)
    }
  }
  $pen.Dispose()
}
# OPTIONS / CREATE / START style: a rounded plate with the label (wide cells), or a small pill over
# its label (square cells).
function Add-Pill($g, $r, [string]$text) {
  if ($r.Width -ge $r.Height * 1.6) {
    $q = Get-Centred $r ($r.Width * 0.9) ($r.Height * 0.72)
    $p = Get-RoundRect $q ($q.Height * 0.5); Add-Body $g $p $q ($q.Height * 0.07); $p.Dispose()
    Write-Label $g $text (Get-Inset $q ($q.Height * 0.12)) $cText 0.7
  } else {
    Write-Label $g $text (New-Rect $r.X $r.Y $r.Width ($r.Height * 0.4)) $cText 0.9
    $q = New-Rect ($r.X + $r.Width * 0.24) ($r.Y + $r.Height * 0.48) ($r.Width * 0.52) ($r.Height * 0.4)
    $p = Get-RoundRect $q ($q.Height * 0.5); Add-Body $g $p $q ($q.Height * 0.1); $p.Dispose()
  }
}
function Add-Bumper($g, $r, [string]$text) {
  $w = [Math]::Min($r.Width * 0.96, $r.Height * 1.7)
  $q = Get-Centred $r $w ($r.Height * 0.62)
  $p = Get-RoundRect $q ($q.Height * 0.32); Add-Body $g $p $q ($q.Height * 0.07); $p.Dispose()
  Write-Label $g $text $q $cText 0.72
}
function Add-Trigger($g, $r, [string]$text) {
  # a trigger seen from the front: rounded top, slightly narrower flat bottom
  $w = [Math]::Min($r.Width * 0.92, $r.Height * 1.25)
  $q = Get-Centred $r $w ($r.Height * 0.9)
  $p = New-Object System.Drawing.Drawing2D.GraphicsPath
  $p.AddArc($q.X, $q.Y, $q.Width, ($q.Height * 0.8), 180, 180)
  $p.AddLine($q.Right, ($q.Y + $q.Height * 0.4), ($q.Right - $q.Width * 0.08), $q.Bottom)
  $p.AddLine(($q.Right - $q.Width * 0.08), $q.Bottom, ($q.X + $q.Width * 0.08), $q.Bottom)
  $p.CloseFigure()
  Add-Body $g $p $q ($q.Height * 0.055); $p.Dispose()
  Write-Label $g $text (New-Rect $q.X ($q.Y + $q.Height * 0.16) $q.Width ($q.Height * 0.8)) $cText 0.56
}
function Add-Arrows($g, [System.Drawing.RectangleF]$q, [System.Drawing.Color]$colour) {
  $cx = $q.X + $q.Width / 2; $cy = $q.Y + $q.Height / 2; $o = $q.Width * 0.39; $s = $q.Width * 0.09
  $b = New-Object System.Drawing.SolidBrush $colour
  foreach ($d in @(@(0, -1), @(0, 1), @(-1, 0), @(1, 0))) {
    $tx = $cx + $d[0] * $o; $ty = $cy + $d[1] * $o; $px = -$d[1]; $py = $d[0]
    $pts = [System.Drawing.PointF[]]@((New-Point ($tx + $d[0] * $s) ($ty + $d[1] * $s)),
      (New-Point ($tx + $px * $s) ($ty + $py * $s)), (New-Point ($tx - $px * $s) ($ty - $py * $s)))
    $g.FillPolygon($b, $pts)
  }
  $b.Dispose()
}
function Add-Stick($g, $r, [string]$text, [bool]$move) {
  $sq = Get-Square $r
  $q = if ($move) { Get-Inset $sq ($sq.Width * 0.2) } else { $sq }
  $q = Add-Disc $g $q
  $pen = New-Object System.Drawing.Pen (New-Colour 255 104 106 114), ([float][Math]::Max(1, $q.Width * 0.04))
  $g.DrawEllipse($pen, (Get-Inset $q ($q.Width * 0.17))); $pen.Dispose()
  Write-Label $g $text (Get-Inset $q ($q.Width * 0.2)) $cText 0.62
  if ($move) { Add-Arrows $g $sq $cText }
}
function Add-Dpad($g, $r, [string]$dir) {
  $q = Get-Inset (Get-Square $r) ($r.Height * 0.05)
  $u = $q.Width / 3; $x = $q.X; $y = $q.Y
  $cross = New-Object System.Drawing.Drawing2D.GraphicsPath
  $cross.AddPath((Get-RoundRect (New-Rect ($x + $u) $y $u (3 * $u)) ($u * 0.28)), $false)
  $cross.AddPath((Get-RoundRect (New-Rect $x ($y + $u) (3 * $u) $u) ($u * 0.28)), $false)
  $cross.FillMode = 'Winding'
  Add-Body $g $cross $q ($q.Width * 0.035)
  $arm = @{ up = @(1, 0); down = @(1, 2); left = @(0, 1); right = @(2, 1) }[$dir]
  $hot = Get-Inset (New-Rect ($x + $arm[0] * $u) ($y + $arm[1] * $u) $u $u) ($u * 0.14)
  $b = New-Object System.Drawing.SolidBrush $cAccent; $p = Get-RoundRect $hot ($u * 0.2); $g.FillPath($b, $p); $p.Dispose(); $b.Dispose()
  $cross.Dispose()
}
function Add-MenuButton($g, $r, [bool]$view) {
  $q = Add-Disc $g $r
  $pen = New-Object System.Drawing.Pen $cText, ([float][Math]::Max(1, $q.Width * 0.065))
  $c = $q.X + $q.Width / 2; $m = $q.Y + $q.Height / 2; $s = $q.Width * 0.19
  if ($view) {
    $g.DrawRectangle($pen, [float]($c - $s * 1.05), [float]($m - $s * 0.95), [float]($s * 1.35), [float]($s * 1.05))
    $g.DrawRectangle($pen, [float]($c - $s * 0.3), [float]($m - $s * 0.1), [float]($s * 1.35), [float]($s * 1.05))
  } else {
    foreach ($k in -1, 0, 1) { $g.DrawLine($pen, [float]($c - $s * 1.05), [float]($m + $k * $s * 0.72), [float]($c + $s * 1.05), [float]($m + $k * $s * 0.72)) }
  }
  $pen.Dispose()
}
function Add-Key($g, [System.Drawing.RectangleF]$r, [string]$text, [double]$fill = 0.74) {
  # a light key cap; labels longer than one character get a wider cap (within the cell)
  $hgt = [Math]::Min($r.Height * 0.86, $r.Width * 0.98)
  $wid = if ($text.Length -gt 1) { [Math]::Min($r.Width * 0.98, $hgt * (0.7 + 0.32 * $text.Length)) } else { $hgt }
  $q = Get-Centred $r $wid $hgt
  $rad = $hgt * 0.2
  $p = Get-RoundRect $q $rad; $b = New-Object System.Drawing.SolidBrush $cKeySide; $g.FillPath($b, $p); $b.Dispose()
  $top = New-Rect ($q.X + $hgt * 0.07) ($q.Y + $hgt * 0.05) ($q.Width - $hgt * 0.14) ($q.Height * 0.8)
  $tp = Get-RoundRect $top ($rad * 0.8); $b = Get-Gradient $top $cKeyTop $cKeyBottom; $g.FillPath($b, $tp); $b.Dispose(); $tp.Dispose()
  $pen = New-Object System.Drawing.Pen $cKeyEdge, ([float][Math]::Max(1, $hgt * 0.05)); $g.DrawPath($pen, $p); $pen.Dispose(); $p.Dispose()
  $arrow = @{ Up = 0; Down = 180; Left = 270; Right = 90 }
  if ($arrow.ContainsKey($text)) { Add-KeyArrow $g $top $arrow[$text] } else { Write-Label $g $text $top $cKeyText $fill }
}
function Add-KeyArrow($g, [System.Drawing.RectangleF]$r, [double]$deg) {
  $cx = $r.X + $r.Width / 2; $cy = $r.Y + $r.Height / 2; $s = [Math]::Min($r.Width, $r.Height) * 0.3
  $st = $g.Save(); $g.TranslateTransform([float]$cx, [float]$cy); $g.RotateTransform([float]$deg)
  $b = New-Object System.Drawing.SolidBrush $cKeyText
  $g.FillPolygon($b, [System.Drawing.PointF[]]@((New-Point 0 (-$s)), (New-Point ($s * 0.9) ($s * 0.15)), (New-Point (-$s * 0.9) ($s * 0.15))))
  $g.FillRectangle($b, [float](-$s * 0.28), [float]0, [float]($s * 0.56), [float]($s * 0.9))
  $b.Dispose(); $g.Restore($st)
}
function Add-Wasd($g, $r) {
  # W over A S D, three keys wide
  $u = [Math]::Min($r.Width / 3, $r.Height / 2)
  $x = $r.X + ($r.Width - 3 * $u) / 2; $y = $r.Y + ($r.Height - 2 * $u) / 2
  Add-Key $g (New-Rect ($x + $u) $y $u $u) 'W' 0.62
  $k = 0
  foreach ($l in 'A', 'S', 'D') { Add-Key $g (New-Rect ($x + $k * $u) ($y + $u) $u $u) $l 0.62; $k++ }
}
function Add-Mouse($g, $r, [string]$which) {
  $sq = Get-Square $r
  $move = $which -eq 'move'
  $box = if ($move) { Get-Inset $sq ($sq.Width * 0.2) } else { Get-Inset $sq ($sq.Width * 0.03) }
  $mw = $box.Width * 0.64; $mh = $box.Height
  $q = New-Rect ($box.X + ($box.Width - $mw) / 2) $box.Y $mw $mh
  $body = Get-RoundRect $q ($mw * 0.48)
  $b = Get-Gradient $q $cKeyTop $cKeyBottom; $g.FillPath($b, $body); $b.Dispose()
  $split = $q.Y + $mh * 0.42
  $hl = New-Object System.Drawing.SolidBrush $cHot
  $old = $g.Clip; $g.SetClip($body, [System.Drawing.Drawing2D.CombineMode]::Intersect)
  if ($which -eq 'L') { $g.FillRectangle($hl, $q.X, $q.Y, [float]($mw / 2), [float]($mh * 0.42)) }
  if ($which -eq 'R') { $g.FillRectangle($hl, [float]($q.X + $mw / 2), $q.Y, [float]($mw / 2), [float]($mh * 0.42)) }
  $g.Clip = $old
  $pen = New-Object System.Drawing.Pen $cKeyEdge, ([float][Math]::Max(1, $mw * 0.065))
  $g.DrawPath($pen, $body)
  $g.DrawLine($pen, $q.X, [float]$split, $q.Right, [float]$split)
  $g.DrawLine($pen, [float]($q.X + $mw / 2), $q.Y, [float]($q.X + $mw / 2), [float]$split)
  $wheel = New-Rect ($q.X + $mw * 0.39) ($q.Y + $mh * 0.1) ($mw * 0.22) ($mh * 0.22)
  $hotWheel = $which -eq 'M' -or $which -eq 'wheel'
  $wb = New-Object System.Drawing.SolidBrush $(if ($hotWheel) { $cHot } else { $cKeyEdge })
  $wp = Get-RoundRect $wheel ($mw * 0.11); $g.FillPath($wb, $wp); $wp.Dispose(); $wb.Dispose()
  $pen.Dispose(); $hl.Dispose(); $body.Dispose()
  if ($move) { Add-Arrows $g $sq $cText }
}
function Add-Glyph($g, [System.Drawing.RectangleF]$r, [string]$spec) {
  $kind, $arg = $spec -split ':', 2
  switch ($kind) {
    'face' { Add-Face $g $r $arg }
    'psface' { Add-PsFace $g $r $arg }
    'pill' { Add-Pill $g $r $arg }
    'bumper' { Add-Bumper $g $r $arg }
    'trigger' { Add-Trigger $g $r $arg }
    'stickclick' { Add-Stick $g $r $arg $false }
    'stickmove' { Add-Stick $g $r $arg $true }
    'dpad' { Add-Dpad $g $r $arg }
    'menu' { Add-MenuButton $g $r $false }
    'view' { Add-MenuButton $g $r $true }
    'key' { Add-Key $g $r $arg }
    'wasd' { Add-Wasd $g $r }
    'mouse' { Add-Mouse $g $r $arg }
    default { throw "unknown glyph $spec" }
  }
}

# --- one texture of one pack; $null when it cannot be written (no original for kept texels)
function Find-Original([string]$name) {
  if (-not (Test-Path $Originals)) { return $null }
  $f = Get-ChildItem $Originals -Recurse -Filter "$name.png" -ErrorAction SilentlyContinue | Select-Object -First 1
  if ($f) { $f.FullName } else { $null }
}
function Test-Covered($tex) {
  # one cell covering the whole texture: nothing of the original is kept
  foreach ($c in $tex.cells) { if ($c.x -le 0 -and $c.y -le 0 -and $c.w -ge $tex.w -and $c.h -ge $tex.h) { return $true } }
  return $false
}
function New-PackImage([string]$pack, $tex, [string]$original) {
  $W = $tex.w * $Scale; $H = $tex.h * $Scale
  $bm = New-Object System.Drawing.Bitmap $W, $H, ([System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
  $g = [System.Drawing.Graphics]::FromImage($bm)
  $g.Clear([System.Drawing.Color]::Transparent)
  if ($original) {
    $img = [System.Drawing.Image]::FromFile($original)
    $g.InterpolationMode = 'HighQualityBicubic'; $g.PixelOffsetMode = 'HighQuality'
    $g.DrawImage($img, 0, 0, $W, $H); $img.Dispose()
  }
  $g.SmoothingMode = 'AntiAlias'; $g.TextRenderingHint = 'AntiAliasGridFit'; $g.PixelOffsetMode = 'HighQuality'
  foreach ($c in $tex.cells) {
    $spec = Get-Spec $pack $tex.context $c.button
    if (-not $spec) { continue }
    # clear the original glyph, draw ours in its box
    $g.CompositingMode = 'SourceCopy'
    $clear = New-Object System.Drawing.SolidBrush ([System.Drawing.Color]::Transparent)
    $g.FillRectangle($clear, ($c.x * $Scale), ($c.y * $Scale), ($c.w * $Scale), ($c.h * $Scale)); $clear.Dispose()
    $g.CompositingMode = 'SourceOver'
    $null = Add-Glyph $g (New-Rect ($c.x * $Scale) ($c.y * $Scale) ($c.w * $Scale) ($c.h * $Scale)) $spec
  }
  $g.Dispose()
  return $bm
}

$packs = 'kbm', 'xbox', 'ps'
$rows = @()
foreach ($tex in $textures) {
  $original = $null
  if (-not (Test-Covered $tex)) {
    $original = Find-Original $tex.name
    if (-not $original) { "skipped $($tex.name): it keeps texels of the game's texture, and no $($tex.name).png was found under $Originals (RFOM_TEX_DUMP)"; continue }
  }
  $row = @()
  foreach ($pack in $packs) {
    # a pack without a glyph for any of the texture's cells leaves the game's texture alone
    $any = @($tex.cells | Where-Object { Get-Spec $pack $tex.context $_.button }).Count -gt 0
    if (-not $any) { continue }
    $bm = New-PackImage $pack $tex $original
    $dir = Join-Path $Out $pack
    New-Item -ItemType Directory -Force $dir | Out-Null
    $bm.Save((Join-Path $dir "$($tex.name).png"), [System.Drawing.Imaging.ImageFormat]::Png)
    $row += $bm
  }
  "wrote $($tex.name) ($($tex.w * $Scale)x$($tex.h * $Scale), $($row.Count) packs)"
  $rows += , $row
}
if ($Preview) {
  # each texture's packs side by side (kbm, xbox, ps) over dark blue-grey, one row per texture
  $pw = 0; $ph = 0
  foreach ($row in $rows) { $w = 0; foreach ($b in $row) { $w += $b.Width + 8 }; $pw = [Math]::Max($pw, $w); $ph += $row[0].Height + 8 }
  $pv = New-Object System.Drawing.Bitmap ([Math]::Max(1, $pw)), ([Math]::Max(1, $ph))
  $g = [System.Drawing.Graphics]::FromImage($pv); $g.Clear((New-Colour 255 52 60 78))
  $y = 0
  foreach ($row in $rows) { $x = 0; foreach ($b in $row) { $g.DrawImage($b, $x, $y, $b.Width, $b.Height); $x += $b.Width + 8 }; $y += $row[0].Height + 8 }
  $g.Dispose(); $pv.Save((Resolve-Root $Preview), [System.Drawing.Imaging.ImageFormat]::Png); $pv.Dispose()
  "preview $Preview"
}
foreach ($row in $rows) { foreach ($b in $row) { $b.Dispose() } }
