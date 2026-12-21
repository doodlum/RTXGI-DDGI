# Hitches while walking: every frame's time (RTXGI_LOG_SLOW_FRAME=0.001 logs them all), from frame 300 on.
# Per run: median, p99, max, and frames over 1.5x / 2x / 3x the run's own median.
param([string[]]$Configs = @('d-20k-dxr', 'd-20k', 'd-20k-dxr', 'd-20k'), [int]$Frames = 3000, [string]$Tag = 'hitch', [string]$Amp = '80', [string]$Legs = '300')
cd J:\ddgi\RTXGI-DDGI
$env:RTXGI_CAMERA_WALK = $Legs; $env:RTXGI_CAMERA_WALK_AMP = $Amp; $env:RTXGI_LOG_SLOW_FRAME = '0.001'
$i = 0
foreach ($cfg in $Configs) {
    $i++
    Get-ChildItem out\run\d3d12 -Filter frame-slow.txt -ErrorAction SilentlyContinue | Remove-Item
    $dir = "out\tests\$Tag\$i-$cfg"; if (Test-Path $dir) { Remove-Item $dir -Recurse -Force }
    $res = & .\samples\test-harness\tools\tests\guard.ps1 -Config $cfg -Frames $Frames -Out $dir
    Copy-Item out\run\d3d12\frame-slow.txt "$dir\frames.txt" -ErrorAction SilentlyContinue
    $ms = @(Get-Content "$dir\frames.txt" -ErrorAction SilentlyContinue | Where-Object { $_ -match '^frame (\d+): ([\d.]+) ms' -and [int]$Matches[1] -ge 300 } | ForEach-Object { [double]$Matches[2] } | Sort-Object)
    if (-not $ms.Count) { "$cfg : " + (($res -split ', last')[0]) + ' (no frames)'; continue }
    $med = $ms[[int]($ms.Count / 2)]
    "{0,-10} {1,5} frames: median {2:N2} p99 {3:N2} max {4:N2} ms; over 1.5x {5}, 2x {6}, 3x {7}" -f $cfg, $ms.Count, $med, $ms[[int]($ms.Count * 0.99)], $ms[-1], @($ms | Where-Object { $_ -gt 1.5 * $med }).Count, @($ms | Where-Object { $_ -gt 2 * $med }).Count, @($ms | Where-Object { $_ -gt 3 * $med }).Count
}
$env:RTXGI_CAMERA_WALK = $null; $env:RTXGI_CAMERA_WALK_AMP = $null; $env:RTXGI_LOG_SLOW_FRAME = $null
