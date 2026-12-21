# Mean luminance (0-255) of each image over a rectangle: regionlum.ps1 -Rect x,y,w,h a.png [b.png ...]
param([int[]] $Rect = @(0, 0, 500, 1080), [Parameter(ValueFromRemainingArguments)] [string[]] $Images)
Add-Type -AssemblyName System.Drawing
foreach ($path in $Images) {
    $bmp = [System.Drawing.Bitmap]::new((Resolve-Path $path).Path)
    $r = [System.Drawing.Rectangle]::new($Rect[0], $Rect[1], [Math]::Min($Rect[2], $bmp.Width - $Rect[0]), [Math]::Min($Rect[3], $bmp.Height - $Rect[1]))
    $data = $bmp.LockBits($r, [System.Drawing.Imaging.ImageLockMode]::ReadOnly, [System.Drawing.Imaging.PixelFormat]::Format24bppRgb)
    $bytes = New-Object byte[] ($data.Stride * $r.Height)
    [System.Runtime.InteropServices.Marshal]::Copy($data.Scan0, $bytes, 0, $bytes.Length)
    $bmp.UnlockBits($data); $bmp.Dispose()
    $sum = 0.0
    for ($y = 0; $y -lt $r.Height; $y++) {
        $row = $y * $data.Stride
        for ($x = 0; $x -lt $r.Width; $x++) {
            $i = $row + $x * 3
            $sum += 0.0722 * $bytes[$i] + 0.7152 * $bytes[$i + 1] + 0.2126 * $bytes[$i + 2]
        }
    }
    "{0,7:N2}  {1}" -f ($sum / ($r.Width * $r.Height)), $path
}
