# Windows replacement for bench4.sh: GPU timestamps instead of repeat-and-subtract.
# usage: bench.ps1 -Modes s-lod,s-dxr [-Tag run1] [-Csv out\tests\bench.csv]
# For each config/x-<mode>.ini: one run to frame 1000, then the mean of the logged 100-frame GPU averages
# over frames 401..1000 (log lines 500..1000) for each GPU stat, plus the mean frame time.
param(
    [Parameter(Mandatory)] [string[]] $Modes,
    [string] $Tag = 'run',
    [string] $Csv
)
$root = (Resolve-Path "$PSScriptRoot\..\..\..\..").Path
if (-not $Csv) { $Csv = Join-Path $root 'out\tests\bench.csv' }
$stats = 'Frame', 'GBuffer', 'DDGI', 'Probe Trace', 'Blend', 'Lighting', 'Relocate', 'Classify', 'Variability', 'Composite'
foreach ($m in $Modes) {
    $out = Join-Path $root "out\tests\$Tag\$m"
    $status = & "$PSScriptRoot\guard.ps1" -Config $m -Out $out
    $lines = Get-Content "$out\log.txt" -ErrorAction SilentlyContinue | Where-Object { $_ -match '^Frame (\d+):' -and [int]$Matches[1] -ge 500 -and [int]$Matches[1] -le 1000 }
    $row = [ordered]@{ tag = $Tag; mode = $m; windows = @($lines).Count; status = ($status -split ',')[0] }
    $ms = @($lines | ForEach-Object { if ($_ -match '^Frame \d+: ([\d.e+-]+) ms/frame') { [double]$Matches[1] } })
    $row['cpuFrame'] = if ($ms.Count) { [math]::Round(($ms | Measure-Object -Average).Average, 3) } else { $null }
    foreach ($s in $stats) {
        $v = @($lines | ForEach-Object { if ($_ -match "\[$([regex]::Escape($s))=([\d.e+-]+)\]") { [double]$Matches[1] } })
        $row["gpu$($s -replace ' ','')"] = if ($v.Count) { [math]::Round(($v | Measure-Object -Average).Average, 3) } else { $null }
    }
    $obj = [pscustomobject]$row
    $obj | Export-Csv -Path $Csv -Append -NoTypeInformation
    "{0,-14} {1,-8} probeTrace {2,7} ms  DDGI {3,7} ms  GPU frame {4,7} ms  ({5} windows, {6})" -f $m, $Tag, $obj.gpuProbeTrace, $obj.gpuDDGI, $obj.gpuFrame, $obj.windows, $obj.status
}
