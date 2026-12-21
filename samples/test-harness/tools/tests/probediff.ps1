# Per-probe mean irradiance (inner 6x6 texels of each 8x8 probe) of a volume's irradiance layers, from F2 dumps:
# probediff.ps1 -Dirs a,b,c -Cascade 0 [-Top 20]: the probes (layer, column, row in storage) by how much darker the
# last dir is than the first, with every dir's value and the probe-data state of the last
param([string[]] $Dirs, [int] $Cascade = 0, [int] $Top = 20)
Add-Type -AssemblyName System.Drawing
function Read-Img([string] $path) {
    $bmp = [System.Drawing.Bitmap]::new($path)
    $r = [System.Drawing.Rectangle]::new(0, 0, $bmp.Width, $bmp.Height)
    $d = $bmp.LockBits($r, [System.Drawing.Imaging.ImageLockMode]::ReadOnly, [System.Drawing.Imaging.PixelFormat]::Format24bppRgb)
    $bytes = New-Object byte[] ($d.Stride * $bmp.Height)
    [System.Runtime.InteropServices.Marshal]::Copy($d.Scan0, $bytes, 0, $bytes.Length)
    $bmp.UnlockBits($d); $o = [pscustomobject]@{ W = $bmp.Width; H = $bmp.Height; S = $d.Stride; B = $bytes }; $bmp.Dispose(); $o
}
$rows = @()
for ($l = 0; $l -lt 16; $l++) {
    $imgs = @()
    foreach ($d in $Dirs) {
        $p = Join-Path $d "DDGIVolume[Cascade $Cascade]-Irradiance-Layer-$l.png"
        if (-not (Test-Path -LiteralPath $p)) { $imgs = $null; break }
        $imgs += ,(Read-Img $p)
    }
    if (-not $imgs) { break }
    $w = [int]($imgs[0].W / 8); $h = [int]($imgs[0].H / 8)
    for ($py = 0; $py -lt $h; $py++) { for ($px = 0; $px -lt $w; $px++) {
        $vals = @()
        foreach ($im in $imgs) {
            $s = 0.0
            for ($y = 1; $y -lt 7; $y++) { for ($x = 1; $x -lt 7; $x++) {
                $i = ($py * 8 + $y) * $im.S + ($px * 8 + $x) * 3
                $s += 0.0722 * $im.B[$i] + 0.7152 * $im.B[$i + 1] + 0.2126 * $im.B[$i + 2]
            } }
            $vals += [Math]::Round($s / 36.0, 1)
        }
        $rows += [pscustomobject]@{ layer = $l; x = $px; z = $py; vals = ($vals -join ' / '); drop = $vals[0] - $vals[-1] }
    } }
}
"probes: $($rows.Count), mean of each: " + (($Dirs | ForEach-Object -Begin { $k = 0 } -Process { $kk = $k; $m = ($rows | ForEach-Object { [double](($_.vals -split ' / ')[$kk]) } | Measure-Object -Average).Average; $k++; [Math]::Round($m, 2) }) -join ' / ')
$rows | Sort-Object drop -Descending | Select-Object -First $Top | Format-Table -AutoSize
