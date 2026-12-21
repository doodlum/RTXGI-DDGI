# Open world suite: per config, one 1000-frame run. Prints probe trace / GPU frame / CPU frame medians and the
# cluster LOD and top level health from the frame-1000 line. Args: config names (default the open world set).
param([string[]]$Configs = @('d-20k', 'd-200k', 'w-200k'), [string]$Tag = 'suite')
cd J:\ddgi\RTXGI-DDGI
function Med($xs) { $s = @($xs | Where-Object { $_ -gt 0 } | Sort-Object); if ($s.Count) { [math]::Round($s[[int][math]::Floor($s.Count / 2)], 2) } else { 'NA' } }
foreach ($cfg in $Configs) {
    $dir = "out\tests\$Tag\$cfg"
    if (Test-Path $dir) { Remove-Item $dir -Recurse -Force }
    $res = & .\samples\test-harness\tools\tests\guard.ps1 -Config $cfg -Frames 1000 -Out $dir
    $status = (($res -split ', last')[0] -split ',')[0]
    $lines = @(Get-Content "$dir\log.txt" -ErrorAction SilentlyContinue | Where-Object { $_ -match '^Frame (\d+):' -and [int]$Matches[1] -ge 300 })
    $pt = Med ($lines | ForEach-Object { [double][regex]::Match($_, '\[\s*Probe Trace=([\d.]+)\]').Groups[1].Value })
    $gf = Med ($lines | ForEach-Object { [double][regex]::Match($_, 'GPU ms \[Frame=([\d.]+)\]').Groups[1].Value })
    $cf = Med ($lines | ForEach-Object { [double][regex]::Match($_, '^Frame \d+: ([\d.]+) ms/frame').Groups[1].Value })
    $ft = Med ($lines | ForEach-Object { [double][regex]::Match($_, 'frame thread mean ([\d.]+)').Groups[1].Value })
    $tl = Med ($lines | ForEach-Object { [double][regex]::Match($_, 'top level ([\d.]+) ms').Groups[1].Value })
    $last = if ($lines.Count) { $lines[-1] } else { '' }
    $cells = [regex]::Match($last, 'in (\d+) cells').Groups[1].Value
    $omit = [regex]::Match($last, '(\d+) instances OMITTED').Groups[1].Value
    $noroom = [regex]::Match($last, '(\d+) cell builds found NO ROOM').Groups[1].Value
    $inst = [regex]::Match($last, '(\d+) instances \(').Groups[1].Value
    $snap = Get-Content "$dir\log.txt" -ErrorAction SilentlyContinue | Select-String 'Cluster LOD snapshot' | Select-Object -Last 1
    "{0,-8} {1}: trace {2} ms, GPU frame {3} ms, CPU frame {4} ms, frame thread {5} ms, top level {6} ms; cells {7}, instances {8}, omitted {9}, no-room {10}" -f $cfg, $status, $pt, $gf, $cf, $ft, $tl, $cells, $inst, ($(if ($omit) { $omit } else { 0 })), ($(if ($noroom) { $noroom } else { 0 }))
    if ($snap) { "         last snapshot: " + ($snap.Line -replace '^Cluster LOD snapshot: ', '') }
}
