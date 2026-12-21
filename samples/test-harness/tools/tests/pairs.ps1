# Hitch statistics on frame pairs (frame i + i+1), robust to runs whose frame times alternate (present pacing).
# Args: run directories holding frames.txt. Frames from 300 on.
param([string[]]$Dirs)
foreach ($d in $Dirs) {
    $r = @(Get-Content "$d\frames.txt" -ErrorAction SilentlyContinue | Where-Object { $_ -match '^frame (\d+): ([\d.]+) ms' -and [int]$Matches[1] -ge 300 } | ForEach-Object { [double]([regex]::Match($_, ': ([\d.]+) ms').Groups[1].Value) })
    if ($r.Count -lt 4) { "{0,-40} no frames" -f $d; continue }
    $pairs = @(for ($i = 0; $i + 1 -lt $r.Count; $i += 2) { $r[$i] + $r[$i + 1] }) | Sort-Object
    $med = $pairs[[int]($pairs.Count / 2)]
    "{0,-40} {1,4} pairs: median {2,6:N2} p99 {3,6:N2} max {4,6:N2} ms; over 2x median {5}, over 1.5x {6}" -f ($d -replace '^.*out\\tests\\', ''), $pairs.Count, $med, $pairs[[int]($pairs.Count * 0.99)], $pairs[-1], @($pairs | Where-Object { $_ -gt 2 * $med }).Count, @($pairs | Where-Object { $_ -gt 1.5 * $med }).Count
}
