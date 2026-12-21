# Windows port of guard.sh: one run of the D3D12 harness, stopped at frame <Frames> (default 1000),
# on a stall, or on a memory limit. Copies log.txt (and any screenshots) to <Out>.
# The harness logs every 100 frames, so <Frames> is a multiple of 100.
# usage: guard.ps1 -Config x-s-lod [-Out dir] [-Frames 1000] [-LoadSec 300] [-StallSec 60] [-MaxGB 12]
# Environment variables (RTXGI_*) set by the caller pass through to the harness.
param(
    [Parameter(Mandatory)] [string] $Config,
    [string] $Out,
    [int] $Frames = 1000,
    [int] $LoadSec = 300,
    [int] $StallSec = 60,
    [double] $MaxGB = 12,
    [switch] $Beside   # run beside an open harness (its own working folder, no busy check): for image checks, not timing
)
$ErrorActionPreference = 'Continue'
$root = (Resolve-Path "$PSScriptRoot\..\..\..\..").Path
$exe = Join-Path $root 'build\samples\bin\d3d12\Release\TestHarness-D3D12.exe'
$cfg = if ($Config -like '*.ini') { $Config } else { "x-$Config.ini" }
if (-not $Out) { $Out = Join-Path $root "out\tests\$($cfg -replace '\.ini$','')" }
$Out = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Out) # absolute: .NET calls resolve against another directory
if (-not $Beside -and (Get-Process -Name TestHarness-D3D12 -ErrorAction SilentlyContinue)) { Write-Output 'BUSY'; exit 1 }

# The configs name the sample root as ../../../samples/test-harness/ from the working directory.
$run = Join-Path $root ($(if ($Beside) { 'out\run\beside' } else { 'out\run\d3d12' }))
New-Item -ItemType Directory -Force $run | Out-Null
Remove-Item "$run\log.txt" -ErrorAction SilentlyContinue
if (-not $env:RTXGI_SCREENSHOT_SEQ) { $env:RTXGI_SCREENSHOT_SEQ = '100000 1 1' }
# Errors go to errors.txt and the harness exits by its own error path: no dialog left waiting for a click
$env:RTXGI_NO_DIALOGS = '1'
Remove-Item "$run\errors.txt", "$run\d3d12-debug.txt" -ErrorAction SilentlyContinue

# (screenshots left in the run folder by earlier runs would be copied out with this one's: gone first)
Get-ChildItem $run -Recurse -File -Filter 'R-BackBuffer-*.png' -ErrorAction SilentlyContinue | Remove-Item -Force -ErrorAction SilentlyContinue
$p = Start-Process -FilePath $exe -ArgumentList "../../../samples/test-harness/config/$cfg" -WorkingDirectory $run -PassThru
$start = Get-Date; $peak = 0.0; $lastN = 0; $lastChange = Get-Date; $status = 'DONE'
while ($true) {
    Start-Sleep -Seconds 1
    if ($p.HasExited) { $status = "EXITED ($($p.ExitCode))"; break }
    if (Test-Path "$run\errors.txt") { Start-Sleep -Seconds 2; $status = 'ERROR'; break } # (its error path may still be running; then it is stopped)
    $p.Refresh(); $gb = $p.WorkingSet64 / 1GB; if ($gb -gt $peak) { $peak = $gb }
    if ($gb -gt $MaxGB) { $status = "OVER LIMIT: $([math]::Round($gb,2)) GB"; break }
    $log = if (Test-Path "$run\log.txt") { Get-Content "$run\log.txt" -ErrorAction SilentlyContinue } else { @() }
    $n = @($log | Where-Object { $_ -match '^Frame \d+:' }).Count
    # (at or past <Frames>: a limit that is not a multiple of 100 stops at the next logged frame)
    if (@($log | Where-Object { $_ -match '^Frame (\d+):' -and [int]$Matches[1] -ge $Frames }).Count) { break }
    if ($n -ne $lastN) { $lastN = $n; $lastChange = Get-Date }
    $since = ((Get-Date) - $lastChange).TotalSeconds
    if ($n -eq 0 -and ((Get-Date) - $start).TotalSeconds -gt $LoadSec) { $status = 'STALLED before the first frame'; break }
    if ($n -gt 0 -and $since -gt $StallSec) { $status = "STALLED at $($n)00 frames"; break }
}
if (-not $p.HasExited) { $p.CloseMainWindow() | Out-Null; if (-not $p.WaitForExit(5000)) { Stop-Process -Id $p.Id -Force } }
[IO.Directory]::CreateDirectory($Out) | Out-Null
Copy-Item "$run\log.txt" "$Out\log.txt" -ErrorAction SilentlyContinue
Copy-Item "$run\d3d12-debug.txt" "$Out\d3d12-debug.txt" -ErrorAction SilentlyContinue
if (Test-Path "$run\errors.txt") { Copy-Item "$run\errors.txt" "$Out\errors.txt"; $status += ': ' + ((Get-Content "$run\errors.txt") -join ' / ') }
Get-ChildItem $run -Recurse -Filter 'R-BackBuffer-*.png' -ErrorAction SilentlyContinue | Copy-Item -Destination $Out
$last = Get-Content "$Out\log.txt" -ErrorAction SilentlyContinue | Where-Object { $_ -match '^Frame ' } | Select-Object -Last 1
"$status, peak $([math]::Round($peak,2)) GB, $([int]((Get-Date) - $start).TotalSeconds) s, last: $last"
