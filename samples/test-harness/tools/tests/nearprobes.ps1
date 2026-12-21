# The cascade's probes within -Radius of a point, from RTXGI_PROBE_DUMP dumps (probes.txt) and F2 irradiance dumps:
# nearprobes.ps1 -Runs "dumpdir=texdir",... -At x,y,z [-Radius 3.6]: storage coords, position, then per run state,
# relocation offset and the probe's mean irradiance (inner 6x6 texels, 0-255 luminance)
param([string[]] $Runs, [double[]] $At, [double] $Radius = 3.6, [int] $Cascade = 0)
Add-Type -AssemblyName System.Drawing
$cache = @{}
function Get-Irr([string] $dir, [int] $l, [int] $x, [int] $z) {
    $k = "$dir|$l"
    if (-not $cache.ContainsKey($k)) { $cache[$k] = [System.Drawing.Bitmap]::new("$dir\DDGIVolume[Cascade $Cascade]-Irradiance-Layer-$l.png") }
    $b = $cache[$k]; $s = 0.0
    for ($y = 1; $y -lt 7; $y++) { for ($xx = 1; $xx -lt 7; $xx++) { $c = $b.GetPixel($x * 8 + $xx, $z * 8 + $y); $s += 0.0722 * $c.B + 0.7152 * $c.G + 0.2126 * $c.R } }
    [Math]::Round($s / 36, 1)
}
$tables = @()
foreach ($r in $Runs) {
    $dump, $tex = $r -split '='
    $t = @{}
    Get-Content "$dump\probes.txt" -TotalCount 2048 | ForEach-Object {
        $f = $_ -split '\s+'
        $p = [double]$f[3], [double]$f[4], [double]$f[5]
        $d = [Math]::Sqrt(($p[0] - $At[0]) * ($p[0] - $At[0]) + ($p[1] - $At[1]) * ($p[1] - $At[1]) + ($p[2] - $At[2]) * ($p[2] - $At[2]))
        if ($d -lt $Radius) { $t["$($f[0]) $($f[1]) $($f[2])"] = [pscustomobject]@{ pos = "$($f[3]) $($f[4]) $($f[5])"; off = "$($f[6]) $($f[7]) $($f[8])"; st = $f[9]; tex = $tex } }
    }
    $tables += , $t
}
foreach ($key in $tables[0].Keys) {
    $s = $key -split ' '
    $line = "$key  at $($tables[0][$key].pos)"
    foreach ($t in $tables) {
        $e = $t[$key]
        if ($e) { $line += "  | st $($e.st) off $($e.off) irr $(Get-Irr $e.tex ([int]$s[1]) ([int]$s[0]) ([int]$s[2]))" } else { $line += "  | -" }
    }
    $line
}
$cache.Values | ForEach-Object { $_.Dispose() }
