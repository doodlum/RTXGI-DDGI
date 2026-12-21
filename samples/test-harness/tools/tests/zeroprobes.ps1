# Active probes with no irradiance (every ray's radiance dropped: too many back faces) in a cascade, from an
# RTXGI_PROBE_DUMP probes.txt and F2 irradiance dumps: zeroprobes.ps1 -Dump dir -Tex dir [-Cascade 0]
param([string] $Dump, [string] $Tex, [int] $Cascade = 0)
Add-Type -AssemblyName System.Drawing
$imgs = @{}
$active = 0; $zero = 0
Get-Content "$Dump\probes.txt" -TotalCount 2048 | ForEach-Object {
    $f = $_ -split '\s+'
    if ([double]$f[9] -lt 0.5) {
        $active++
        $l = [int]$f[1]
        if (-not $imgs.ContainsKey($l)) { $imgs[$l] = [System.Drawing.Bitmap]::new("$Tex\DDGIVolume[Cascade $Cascade]-Irradiance-Layer-$l.png") }
        $b = $imgs[$l]; $m = 0
        foreach ($y in 2, 4, 6) { foreach ($x in 2, 4, 6) { $c = $b.GetPixel([int]$f[0] * 8 + $x, [int]$f[2] * 8 + $y); $m = [Math]::Max($m, [Math]::Max($c.R, [Math]::Max($c.G, $c.B))) } }
        if ($m -eq 0) { $zero++ }
    }
}
$imgs.Values | ForEach-Object { $_.Dispose() }
"active $active, black $zero"
