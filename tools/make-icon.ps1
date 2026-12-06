# Draws the application icon and writes it as a multi-size .ico file.
#
#   pwsh tools\make-icon.ps1 [-Out src\app.ico] [-Preview preview.png]
#
# The design is a dark rounded tile holding a small treemap of bright gradient blocks.
# Up to 32 px the blocks are fewer and snapped to whole pixels so they stay crisp.
# Sizes up to 48 px are stored as 32-bit bitmaps, larger ones as PNG.
param(
    [string]$Out = (Join-Path $PSScriptRoot '..\src\app.ico'),
    [string]$Preview = '',  # optional PNG showing every size on a light and a dark background
    [int]$BoltFrom = 24     # smallest size that shows the lightning bolt
)
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing.Common

$sizes = 16, 20, 24, 32, 40, 48, 64, 96, 128, 256

function Rgb([string]$hex, [int]$alpha = 255) {
    [System.Drawing.Color]::FromArgb($alpha, [System.Drawing.ColorTranslator]::FromHtml($hex))
}

# Top and bottom colour of each treemap block.
$palette = @{
    A = (Rgb '#38BDF8'), (Rgb '#2563EB')   # sky to blue
    B = (Rgb '#C084FC'), (Rgb '#DB2777')   # violet to pink
    C = (Rgb '#FCD34D'), (Rgb '#F97316')   # amber to orange
    D = (Rgb '#6EE7B7'), (Rgb '#059669')   # emerald
    E = (Rgb '#E2E8F0'), (Rgb '#94A3B8')   # slate
}

function Block([string]$key, [double]$x0, [double]$y0, [double]$x1, [double]$y1) {
    [pscustomobject]@{ Key = $key; X = $x0; Y = $y0; W = $x1 - $x0; H = $y1 - $y0 }
}

# The blocks of one size, in pixels.
function Get-Layout([int]$size) {
    if ($size -ge 40) {
        # The 256-unit design, with every edge on a whole pixel.
        $s = $size / 256.0
        $r = { param($v) [math]::Round($v * $s) }
        return @(
            Block A (& $r 36) (& $r 36) (& $r 132) (& $r 220)
            Block B (& $r 140) (& $r 36) (& $r 220) (& $r 128)
            Block C (& $r 140) (& $r 136) (& $r 178) (& $r 220)
            Block D (& $r 186) (& $r 136) (& $r 220) (& $r 174)
            Block E (& $r 186) (& $r 182) (& $r 220) (& $r 220)
        )
    }
    # Small sizes: the same proportions on a pixel grid with 1 px gaps.
    $lo = [int][math]::Round($size * 0.14)
    $hi = $size - $lo
    $ax = $lo + [int][math]::Round(($hi - $lo - 1) * 0.52)
    $by = $lo + [int][math]::Round(($hi - $lo - 1) * 0.5)
    $blocks = @(
        Block A $lo $lo $ax $hi
        Block B ($ax + 1) $lo $hi $by
    )
    if ($size -lt 24) { return $blocks + @(Block C ($ax + 1) ($by + 1) $hi $hi) }
    $cx = ($ax + 1) + [int][math]::Round(($hi - $ax - 2) * 0.62)
    $blocks += Block C ($ax + 1) ($by + 1) $cx $hi
    if ($size -lt 32) { return $blocks + @(Block D ($cx + 1) ($by + 1) $hi $hi) }
    $dy = ($by + 1) + [int][math]::Round(($hi - $by - 2) * 0.5)
    $blocks + @(
        Block D ($cx + 1) ($by + 1) $hi $dy
        Block E ($cx + 1) ($dy + 1) $hi $hi
    )
}

function New-RoundRect([double]$x, [double]$y, [double]$w, [double]$h, [double]$r) {
    $p = [System.Drawing.Drawing2D.GraphicsPath]::new()
    if ($r -lt 0.25) {
        $p.AddRectangle([System.Drawing.RectangleF]::new($x, $y, $w, $h))
    } else {
        $d = [math]::Min(2 * $r, [math]::Min($w, $h))
        $p.AddArc($x, $y, $d, $d, 180, 90)
        $p.AddArc($x + $w - $d, $y, $d, $d, 270, 90)
        $p.AddArc($x + $w - $d, $y + $h - $d, $d, $d, 0, 90)
        $p.AddArc($x, $y + $h - $d, $d, $d, 90, 90)
        $p.CloseFigure()
    }
    , $p
}

# A vertical gradient over the rectangle. The brush rectangle is a pixel larger on each
# side, since GDI+ wraps the gradient around at its edges.
function New-VerticalBrush([double]$x, [double]$y, [double]$w, [double]$h, $top, $bottom) {
    [System.Drawing.Drawing2D.LinearGradientBrush]::new(
        [System.Drawing.RectangleF]::new($x, $y - 1, $w, $h + 2), $top, $bottom,
        [System.Drawing.Drawing2D.LinearGradientMode]::Vertical)
}

function New-IconBitmap([int]$size) {
    $bmp = [System.Drawing.Bitmap]::new($size, $size, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::AntiAlias
    $g.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::HighQuality
    $g.CompositingQuality = [System.Drawing.Drawing2D.CompositingQuality]::HighQuality
    $g.Clear([System.Drawing.Color]::Transparent)
    $s = $size / 256.0

    # The tile: deep navy, lighter towards the top left, with a faint light rim.
    $t = if ($size -ge 32) { [math]::Max(1, [math]::Round(8 * $s)) } else { 0 }
    $tw = $size - 2 * $t
    $tr = if ($size -ge 40) { 52 * $s } else { $size * 0.2 }
    $tile = New-RoundRect $t $t $tw $tw $tr
    $fill = [System.Drawing.Drawing2D.LinearGradientBrush]::new(
        [System.Drawing.PointF]::new($t - 1, $t - 1), [System.Drawing.PointF]::new($size - $t + 1, $size - $t + 1),
        (Rgb '#2E4178'), (Rgb '#0A0F1F'))
    $g.FillPath($fill, $tile)
    $rimW = [math]::Max(1.0, 3 * $s)
    $rim = New-RoundRect ($t + $rimW / 2) ($t + $rimW / 2) ($tw - $rimW) ($tw - $rimW) ([math]::Max(0, $tr - $rimW / 2))
    $pen = [System.Drawing.Pen]::new((Rgb '#FFFFFF' ($size -ge 40 ? 46 : 36)), $rimW)
    $g.DrawPath($pen, $rim)

    # The treemap, each block casting a soft shadow on the tile.
    $br = if ($size -ge 40) { 8 * $s } else { 0 }
    $layout = Get-Layout $size
    if ($size -ge 48) {
        $shadow = [System.Drawing.SolidBrush]::new((Rgb '#000000' 90))
        foreach ($b in $layout) {
            $g.FillPath($shadow, (New-RoundRect $b.X ($b.Y + 4 * $s) $b.W $b.H $br))
        }
    }
    foreach ($b in $layout) {
        if ($b.W -le 0 -or $b.H -le 0) { continue }
        $path = New-RoundRect $b.X $b.Y $b.W $b.H $br
        $colors = $palette[$b.Key]
        $g.FillPath((New-VerticalBrush $b.X $b.Y $b.W $b.H $colors[0] $colors[1]), $path)
        if ($size -ge 48) {
            # A soft sheen over the upper half.
            $g.SetClip($path)
            $g.FillRectangle((New-VerticalBrush $b.X $b.Y $b.W ($b.H * 0.5) (Rgb '#FFFFFF' 70) (Rgb '#FFFFFF' 0)),
                $b.X, $b.Y, $b.W, $b.H * 0.5)
            $g.ResetClip()
        }
    }

    # A lightning bolt across the largest block: the point of the program is speed. The
    # outline is designed for block A of the 256-unit layout and fitted to its actual box.
    if ($size -ge $BoltFrom) {
        $a = $layout | Where-Object Key -EQ 'A'
        $fx = $a.W / 96.0; $fy = $a.H / 184.0
        $pts = (88, 54), (116, 54), (91, 110), (114, 110), (66, 206), (80, 134), (56, 134)
        $bolt = [System.Drawing.Drawing2D.GraphicsPath]::new()
        $bolt.AddPolygon([System.Drawing.PointF[]]($pts | ForEach-Object {
                    [System.Drawing.PointF]::new($a.X + ($_[0] - 36) * $fx, $a.Y + ($_[1] - 36) * $fy) }))
        $m = [System.Drawing.Drawing2D.Matrix]::new()
        $m.Translate(0, [math]::Max(1, 4 * $s))
        $boltShadow = $bolt.Clone()
        $boltShadow.Transform($m)
        $g.FillPath([System.Drawing.SolidBrush]::new((Rgb '#0B1E4D' 110)), $boltShadow)
        $g.FillPath((New-VerticalBrush $a.X $a.Y $a.W $a.H (Rgb '#FFFFFF') (Rgb '#DBEAFE')), $bolt)
    }
    $g.Dispose()
    , $bmp
}

# A 32-bit icon bitmap: header, colour rows bottom up, then the 1-bit transparency mask.
function Get-DibBytes([System.Drawing.Bitmap]$bmp) {
    $w = $bmp.Width; $h = $bmp.Height
    $data = $bmp.LockBits([System.Drawing.Rectangle]::new(0, 0, $w, $h),
        [System.Drawing.Imaging.ImageLockMode]::ReadOnly, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $raw = [byte[]]::new($data.Stride * $h)
    [Runtime.InteropServices.Marshal]::Copy($data.Scan0, $raw, 0, $raw.Length)
    $stride = $data.Stride
    $bmp.UnlockBits($data)

    $maskStride = [int][math]::Ceiling($w / 32.0) * 4
    $ms = [IO.MemoryStream]::new()
    $bw = [IO.BinaryWriter]::new($ms)
    $bw.Write([uint32]40); $bw.Write([int32]$w); $bw.Write([int32](2 * $h))
    $bw.Write([uint16]1); $bw.Write([uint16]32); $bw.Write([uint32]0)
    $bw.Write([uint32]($w * $h * 4 + $maskStride * $h))
    $bw.Write([int32]0); $bw.Write([int32]0); $bw.Write([uint32]0); $bw.Write([uint32]0)
    for ($y = $h - 1; $y -ge 0; $y--) { $bw.Write($raw, $y * $stride, $w * 4) }
    for ($y = $h - 1; $y -ge 0; $y--) {
        $row = [byte[]]::new($maskStride)
        for ($x = 0; $x -lt $w; $x++) {
            if ($raw[$y * $stride + $x * 4 + 3] -eq 0) { $row[$x -shr 3] = $row[$x -shr 3] -bor (0x80 -shr ($x -band 7)) }
        }
        $bw.Write($row)
    }
    $bw.Flush()
    , $ms.ToArray()
}

function Get-PngBytes([System.Drawing.Bitmap]$bmp) {
    $ms = [IO.MemoryStream]::new()
    $bmp.Save($ms, [System.Drawing.Imaging.ImageFormat]::Png)
    , $ms.ToArray()
}

$bitmaps = @{}
foreach ($size in $sizes) { $bitmaps[$size] = New-IconBitmap $size }

$images = foreach ($size in $sizes) {
    $bytes = if ($size -le 48) { Get-DibBytes $bitmaps[$size] } else { Get-PngBytes $bitmaps[$size] }
    [pscustomobject]@{ Size = $size; Bytes = $bytes }
}

$Out = [IO.Path]::GetFullPath($Out)
$fs = [IO.File]::Create($Out)
try {
    $bw = [IO.BinaryWriter]::new($fs)
    $bw.Write([uint16]0); $bw.Write([uint16]1); $bw.Write([uint16]$images.Count)
    $offset = 6 + 16 * $images.Count
    foreach ($img in $images) {
        $bw.Write([byte]($img.Size -band 0xFF)); $bw.Write([byte]($img.Size -band 0xFF))   # 256 is written as 0
        $bw.Write([byte]0); $bw.Write([byte]0); $bw.Write([uint16]1); $bw.Write([uint16]32)
        $bw.Write([uint32]$img.Bytes.Length); $bw.Write([uint32]$offset)
        $offset += $img.Bytes.Length
    }
    foreach ($img in $images) { $bw.Write($img.Bytes) }
    $bw.Flush()
} finally { $fs.Dispose() }
"wrote $Out ($((Get-Item $Out).Length) bytes, sizes $($sizes -join ', '))"

if ($Preview) {
    # Every size at its own scale on light and dark, then 16, 24 and 32 px enlarged.
    $pad = 12
    $rowH = 256 + 2 * $pad
    $width = [int](($sizes | Measure-Object -Sum).Sum + $pad * ($sizes.Count + 1))
    $zoom = 8
    $height = [int](2 * $rowH + 32 * $zoom + 2 * $pad)
    $canvas = [System.Drawing.Bitmap]::new($width, $height)
    $g = [System.Drawing.Graphics]::FromImage($canvas)
    $g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::NearestNeighbor
    $g.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::Half
    $g.FillRectangle([System.Drawing.SolidBrush]::new((Rgb '#F3F3F3')), 0, 0, $width, $rowH)
    $g.FillRectangle([System.Drawing.SolidBrush]::new((Rgb '#202020')), 0, $rowH, $width, $canvas.Height - $rowH)
    foreach ($row in 0, 1) {
        $x = $pad
        foreach ($size in $sizes) {
            $g.DrawImage($bitmaps[$size], $x, $row * $rowH + $rowH - $pad - $size, $size, $size)
            $x += $size + $pad
        }
    }
    $x = $pad
    foreach ($size in 16, 24, 32) {
        $g.DrawImage($bitmaps[$size], $x, 2 * $rowH + $pad, $size * $zoom, $size * $zoom)
        $x += $size * $zoom + $pad
    }
    $g.Dispose()
    $canvas.Save([IO.Path]::GetFullPath($Preview), [System.Drawing.Imaging.ImageFormat]::Png)
    "wrote preview $Preview"
}
