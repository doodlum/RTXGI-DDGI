# Windows port of imgdiff.py: mean and 95th percentile absolute difference (0-255) over the left 62% of the image
# (no UI panel), mean luminance of both, and the share of pixels whose largest channel differs by more than 16.
# usage: imgdiff.ps1 a.png b.png
param([Parameter(Mandatory)] [string] $A, [Parameter(Mandatory)] [string] $B)
Add-Type -AssemblyName System.Drawing
function Get-Pixels([string] $path) {
    $bmp = [System.Drawing.Bitmap]::new((Resolve-Path $path).Path)
    $rect = [System.Drawing.Rectangle]::new(0, 0, $bmp.Width, $bmp.Height)
    $data = $bmp.LockBits($rect, [System.Drawing.Imaging.ImageLockMode]::ReadOnly, [System.Drawing.Imaging.PixelFormat]::Format24bppRgb)
    $bytes = New-Object byte[] ($data.Stride * $bmp.Height)
    [System.Runtime.InteropServices.Marshal]::Copy($data.Scan0, $bytes, 0, $bytes.Length)
    $r = [pscustomobject]@{ W = $bmp.Width; H = $bmp.Height; Stride = $data.Stride; Bytes = $bytes }
    $bmp.UnlockBits($data); $bmp.Dispose(); $r
}
$pa = Get-Pixels $A; $pb = Get-Pixels $B
Add-Type -TypeDefinition @'
public static class ImgDiff {
    public static double[] Run(byte[] a, byte[] b, int w, int h, int stride) {
        int cw = (int)(w * 0.62); long n = (long)cw * h * 3; double sum = 0, la = 0, lb = 0; long over = 0;
        int[] hist = new int[256];
        for (int y = 0; y < h; y++) for (int x = 0; x < cw; x++) {
            int i = y * stride + x * 3; int mx = 0;
            for (int c = 0; c < 3; c++) { int d = a[i + c] - b[i + c]; if (d < 0) d = -d; sum += d; hist[d]++; if (d > mx) mx = d; la += a[i + c]; lb += b[i + c]; }
            if (mx > 16) over++;
        }
        long target = (long)(0.95 * n), acc = 0; int p95 = 0;
        for (int v = 0; v < 256; v++) { acc += hist[v]; if (acc >= target) { p95 = v; break; } }
        return new double[] { sum / n, p95, la / n, lb / n, 100.0 * over / ((long)cw * h) };
    }
}
'@
$r = [ImgDiff]::Run($pa.Bytes, $pb.Bytes, $pa.W, $pa.H, $pa.Stride)
"mean abs {0:N2}  p95 {1}  mean luminance {2:N1} vs {3:N1} ({4:N1}%)  pixels over 16: {5:N2}%" -f $r[0], $r[1], $r[2], $r[3], (100 * ($r[2] - $r[3]) / [math]::Max($r[3], 1e-3)), $r[4]
