# Windows port of tools/tests/finalbatch2.sh: GPU-timestamp timings, software vs hardware images, moving-world runs.
cd J:\ddgi\RTXGI-DDGI
$O = 'out\tests\final'; New-Item -ItemType Directory -Force $O | Out-Null
$C = 'samples\test-harness\config'
function Med($xs) { $s = @($xs | Where-Object { $_ -gt 0 } | Sort-Object); if ($s.Count) { [math]::Round($s[[int][math]::Floor($s.Count / 2)], 2) } else { 'NA' } }
function Run($cfg, $tag, $frames, [hashtable]$envs) {
    if (-not (Test-Path "$C\x-$cfg.ini")) { "$tag : no config x-$cfg.ini"; return $null }
    foreach ($k in $envs.Keys) { Set-Item "env:$k" $envs[$k] }
    Get-ChildItem out\run\d3d12 -Include frame-slow.txt, 'R-BackBuffer-*.png' -Recurse -ErrorAction SilentlyContinue | Remove-Item
    $dir = "$O\$tag"; if (Test-Path $dir) { Remove-Item $dir -Recurse -Force }
    $res = & .\samples\test-harness\tools\tests\guard.ps1 -Config $cfg -Frames $frames -Out $dir
    foreach ($k in $envs.Keys) { Remove-Item "env:$k" -ErrorAction SilentlyContinue }
    Copy-Item out\run\d3d12\frame-slow.txt "$dir\frames.txt" -ErrorAction SilentlyContinue
    Get-ChildItem out\run\d3d12 -Filter 'R-BackBuffer-*.png' -Recurse -ErrorAction SilentlyContinue | ForEach-Object { Copy-Item $_.FullName "$dir\$($_.Name)" }
    return (($res -split ', last')[0] -split ',')[0]
}
function Timing($tag) {
    $lines = @(Get-Content "$O\$tag\log.txt" -ErrorAction SilentlyContinue | Where-Object { $_ -match '^Frame (\d+):' -and [int]$Matches[1] -ge 300 })
    "{0,-14} probe trace {1,5} ms, DDGI {2,5} ms, GPU frame {3,5} ms" -f $tag, (Med ($lines | ForEach-Object { [double][regex]::Match($_, 'Probe Trace=([\d.]+)').Groups[1].Value })), (Med ($lines | ForEach-Object { [double][regex]::Match($_, '\[DDGI=([\d.]+)').Groups[1].Value })), (Med ($lines | ForEach-Object { [double][regex]::Match($_, 'GPU ms \[Frame=([\d.]+)').Groups[1].Value }))
}
function Hitch($tag) {
    $ms = @(Get-Content "$O\$tag\frames.txt" -ErrorAction SilentlyContinue | Where-Object { $_ -match '^frame (\d+): ([\d.]+) ms' -and [int]$Matches[1] -ge 300 } | ForEach-Object { [double]$Matches[2] } | Sort-Object)
    if (-not $ms.Count) { "{0,-14} no frames" -f $tag; return }
    $med = $ms[[int]($ms.Count / 2)]
    "{0,-14} {1,5} frames: median {2:N2} p99 {3:N2} max {4:N2} ms; over 2x median {5}, over 3x {6}" -f $tag, $ms.Count, $med, $ms[[int]($ms.Count * 0.99)], $ms[-1], @($ms | Where-Object { $_ -gt 2 * $med }).Count, @($ms | Where-Object { $_ -gt 3 * $med }).Count
}
function Compare-Shots($a, $b, $label) {
    $pa = Get-ChildItem "$O\$a" -Filter 'R-BackBuffer-*.png' -ErrorAction SilentlyContinue | Sort-Object Name | Select-Object -Last 1
    $pb = Get-ChildItem "$O\$b" -Filter 'R-BackBuffer-*.png' -ErrorAction SilentlyContinue | Sort-Object Name | Select-Object -Last 1
    if (-not $pa -or -not $pb) { "$label : missing image"; return }
    "$label : " + (& .\samples\test-harness\tools\tests\imgdiff.ps1 $pa.FullName $pb.FullName)
}

"== Timings and images (frame 900 screenshot)"
$shot = @{ RTXGI_SCREENSHOT_SEQ = '900 1 1' }
$timed = 's-lod', 's-dxr', 's-lod-h', 's-dxr-h', 's-lod-ac', 's-dxr-ac', 'w-lod', 'w-dxr', 'w-lod-h', 'w-dxr-h', 'w-lod-ac', 'w-dxr-ac', 'w-lod-rr', 'w-dxr-rr', 'w-lod-r45', 'w-dxr-r45', 'w-lod-ov', 'w-dxr-ov', 'w-lod-ov-ac', 'w-dxr-ov-ac', 'd-20k', 'd-20k-dxr', 'd-20k-ac', 'd-20k-dxr-ac', 'd-20k-rr', 'd-20k-dxr-rr', 'd-20k-static', 'd-20k-mov', 'd-rest', 'a-0', 'a-1', 'a-2', 'a-3'
foreach ($m in $timed) { $r = Run $m $m 1000 $shot; if ($r) { (Timing $m) + "  [$r]" } }
"== Lights (32 point lights)"
foreach ($m in 's-lod', 's-dxr', 's-lod-ac', 's-dxr-ac') { $r = Run $m "$m.l32" 600 @{ RTXGI_TEST_LIGHTS = '32' }; if ($r) { Timing "$m.l32" } }
$r = Run 's-lod' 's-lod.l32all' 600 @{ RTXGI_TEST_LIGHTS = '32'; RTXGI_LIGHTS_ALL = '1' }; if ($r) { Timing 's-lod.l32all' }
"== Software against hardware, and half-length rays"
Compare-Shots s-lod s-dxr 'Sponza sw vs hw'; Compare-Shots s-lod-ac s-dxr-ac 'Sponza schedule sw vs hw'; Compare-Shots w-lod w-dxr '100 Sponzas sw vs hw'
Compare-Shots w-lod-rr w-dxr-rr '100 Sponzas rotated sw vs hw'; Compare-Shots w-lod-ov w-dxr-ov 'pile sw vs hw'; Compare-Shots d-20k d-20k-dxr 'd-20k sw vs hw'
Compare-Shots s-lod-h s-lod 'Sponza half vs full'; Compare-Shots w-lod-h w-lod '100 Sponzas half vs full'; Compare-Shots w-lod-h w-dxr-h '100 Sponzas half sw vs hw'
Compare-Shots s-lod-ac s-lod 'Sponza schedule vs full update'
"== Moving world (every frame timed from frame 300)"
$all = @{ RTXGI_LOG_SLOW_FRAME = '0.001' }
$walk = @{ RTXGI_LOG_SLOW_FRAME = '0.001'; RTXGI_CAMERA_WALK = '600'; RTXGI_CAMERA_WALK_AMP = '80' }
$null = Run 'd-rest' 'v-rest' 1000 $all; Hitch 'v-rest'
$null = Run 'd-rest' 'v-restwalk' 1000 @{ RTXGI_LOG_SLOW_FRAME = '0.001'; RTXGI_CAMERA_WALK = '300' }; Hitch 'v-restwalk'
$null = Run 'd-20k-mov' 'v-mov' 1000 $all; Hitch 'v-mov'
$null = Run 'w-lod' 'v-walk' 1500 $walk; Hitch 'v-walk'
$null = Run 'w-stream' 'v-stream' 1500 $walk; Hitch 'v-stream'
$null = Run 'w-200k' 'v-w-200k' 1500 $walk; Hitch 'v-w-200k'
$null = Run 'd-200k-over' 'v-200k-over' 1000 $all; Hitch 'v-200k-over'
$null = Run 'w-lod' 'v-jump' 1000 @{ RTXGI_LOG_SLOW_FRAME = '0.001'; RTXGI_CAMERA_JUMP = '400 90' }; Hitch 'v-jump'
$null = Run 'w-lod-ac' 'v-jump-ac' 1000 @{ RTXGI_LOG_SLOW_FRAME = '0.001'; RTXGI_CAMERA_JUMP = '400 90'; RTXGI_SCREENSHOT_SEQ = '398 2 8' }; Hitch 'v-jump-ac'
$null = Run 's-lod-ac' 'v-world-ac' 1000 @{ RTXGI_LOG_SLOW_FRAME = '0.001'; RTXGI_WORLD_CHANGE = '400'; RTXGI_SCREENSHOT_SEQ = '398 2 8' }; Hitch 'v-world-ac'
foreach ($set in @(@('v-jump-ac', 'after a teleport'), @('v-world-ac', 'after world change'))) {
    $imgs = @(Get-ChildItem "$O\$($set[0])" -Filter 'R-BackBuffer-*.png' -ErrorAction SilentlyContinue | Sort-Object { [int]($_.BaseName -replace '\D', '') })
    if ($imgs.Count -ge 2) { for ($i = 1; $i -lt $imgs.Count; $i++) { "$($set[0]) $($set[1]): shot $i vs last: " + (& .\samples\test-harness\tools\tests\imgdiff.ps1 $imgs[$i - 1].FullName $imgs[-1].FullName) } }
}
foreach ($m in 'now', 'slow') { $null = Run "d-wake-$m" "v-wake-$m" 1000 @{ RTXGI_SCREENSHOT_SEQ = '900 1 1' } }
Compare-Shots v-wake-slow v-wake-now 'wake slow vs now'
"ALL DONE"
