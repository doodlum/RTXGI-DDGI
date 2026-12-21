# Temporal flicker in a screenshot sequence: the mean of |I(t+1) - 2 I(t) + I(t-1)| (luminance, 0..255) over the
# image, frame by frame. A smooth change (the moving cube, light settling) has a small second difference; light
# that jumps and comes back (flicker) has a large one. Also writes a heat map of where it flickers.
#   flicker.ps1 <dir with R-BackBuffer-<i>.png> [-Out heat.png]
param([Parameter(Mandatory)] [string] $Dir, [string] $Out = '', [int[]] $Rect = @(), [int] $Block = 1, [int] $Top = 0)
Add-Type -ReferencedAssemblies System.Drawing -TypeDefinition @"
using System; using System.Drawing; using System.Drawing.Imaging; using System.Runtime.InteropServices;
public static class Flicker {
    // The image averaged in b x b blocks (b > 1): per-pixel noise averages out, so what is left is light that changes over
    // an area (a probe), the flicker an eye sees from a distance
    public static float[] Blocks(float[] l, int w, int h, int b, out int bw, out int bh) {
        bw = w / b; bh = h / b; var r = new float[bw * bh];
        for (int y = 0; y < bh * b; y++) for (int x = 0; x < bw * b; x++) r[(y / b) * bw + x / b] += l[y * w + x];
        for (int i = 0; i < r.Length; i++) r[i] /= b * b;
        return r;
    }
    public static float[] Lum(string path, out int w, out int h) {
        using (var bmp = new Bitmap(path)) {
            w = bmp.Width; h = bmp.Height;
            var d = bmp.LockBits(new Rectangle(0, 0, w, h), ImageLockMode.ReadOnly, PixelFormat.Format32bppArgb);
            var px = new byte[d.Stride * h]; Marshal.Copy(d.Scan0, px, 0, px.Length); bmp.UnlockBits(d);
            var l = new float[w * h];
            for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) { int i = y * d.Stride + x * 4; l[y * w + x] = 0.0722f * px[i] + 0.7152f * px[i + 1] + 0.2126f * px[i + 2]; }
            return l;
        }
    }
    public static int W, X0, Y0, X1, Y1;
    public static double Second(float[] a, float[] b, float[] c, float[] acc) {
        if (X1 > X0) { double r = 0; int n = 0; for (int y = Y0; y < Y1; y++) for (int x = X0; x < X1; x++) { int i = y * W + x; float v = Math.Abs(c[i] - 2f * b[i] + a[i]); r += v; acc[i] += v; n++; } return r / n; }
        double s = 0; for (int i = 0; i < b.Length; i++) { float v = Math.Abs(c[i] - 2f * b[i] + a[i]); s += v; acc[i] += v; } return s / b.Length;
    }
    public static void Heat(float[] acc, int w, int h, float scale, string path) {
        using (var bmp = new Bitmap(w, h)) {
            for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) { int v = (int)Math.Min(255f, acc[y * w + x] * scale); bmp.SetPixel(x, y, Color.FromArgb(v, v, v)); }
            bmp.Save(path, ImageFormat.Png);
        }
    }
}
"@
$files = Get-ChildItem $Dir -Filter 'R-BackBuffer-*.png' | Sort-Object { [int]($_.BaseName -replace '.*-', '') }
if ($files.Count -lt 3) { "need at least 3 frames"; exit 1 }
# -Block <b>: measure on b x b block means (and -Rect, -Out in blocks)
function Read-Lum([string] $path) {
    $w = 0; $h = 0; $l = [Flicker]::Lum($path, [ref]$w, [ref]$h)
    if ($Block -gt 1) { $bw = 0; $bh = 0; $l = [Flicker]::Blocks($l, $w, $h, $Block, [ref]$bw, [ref]$bh); $w = $bw; $h = $bh }
    $script:w = $w; $script:h = $h; return ,$l
}
$w = 0; $h = 0
$prev2 = Read-Lum $files[0].FullName
$prev1 = Read-Lum $files[1].FullName
$acc = New-Object float[] ($w * $h)
[Flicker]::W = $w; if ($Rect.Count -eq 4) { [Flicker]::X0 = $Rect[0]; [Flicker]::Y0 = $Rect[1]; [Flicker]::X1 = $Rect[0] + $Rect[2]; [Flicker]::Y1 = $Rect[1] + $Rect[3] }
$vals = @()
for ($i = 2; $i -lt $files.Count; $i++) {
    $cur = Read-Lum $files[$i].FullName
    $vals += [Flicker]::Second($prev2, $prev1, $cur, $acc)
    $prev2 = $prev1; $prev1 = $cur
}
$m = $vals | Measure-Object -Average -Maximum
if ($env:FLICKER_LIST) { ($vals | % { "{0:N2}" -f $_ }) -join " " }
"{0}: {1} frames, flicker mean {2:N3} max {3:N3}" -f (Split-Path $Dir -Leaf), $files.Count, $m.Average, $m.Maximum
if ($Out) { [Flicker]::Heat($acc, $w, $h, [float](255.0 / [Math]::Max(1, $vals.Count * 8)), $Out) }
# -Top <n>: the n places (pixel coordinates; blocks with -Block) that flickered most, with their mean flicker
if ($Top -gt 0) {
    $b = [Math]::Max(1, $Block); $n = $vals.Count
    $idx = 0..($acc.Length - 1) | Sort-Object { -$acc[$_] } | Select-Object -First $Top
    $idx | % { "  ({0},{1}) {2:N2}" -f (($_ % $w) * $b), ([Math]::Floor($_ / $w) * $b), ($acc[$_] / $n) }
}
