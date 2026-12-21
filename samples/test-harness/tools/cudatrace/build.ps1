# Builds cudatrace.exe and the cubins (sm_89 here; add architectures to $archs for other GPUs).
# Needs Visual Studio's vcvars64.bat and CUDA's nvcc on PATH. Output beside this script, in bin/.
param([string[]]$archs = @("89"), [int]$Block = 64, [string]$Extra = "")
$here = $PSScriptRoot
$root = (Resolve-Path "$here\..\..\..\..").Path
$vcvars = "I:\Microsoft Visual Studio\Product\VC\Auxiliary\Build\vcvars64.bat"
New-Item -ItemType Directory -Force "$here\bin" | Out-Null
$src = $here -replace '\\','/'
$cmds = @()
foreach ($a in $archs) { $cmds += "nvcc -cubin -arch=sm_$a -O3 -DSWT_BLOCK=$Block $Extra -Xptxas -v -o `"$here\bin\SWTrace_sm$a.cubin`" `"$here\SWTrace.cu`"" }
$cmds += "cl /nologo /O2 /EHsc /std:c++17 /DSOURCE_DIR=\`"$src\`" /DSOURCE_DIR_W=L\`"$src\`" /I`"$root\thirdparty\nvapi`" `"$here\main.cpp`" /Fe`"$here\bin\cudatrace.exe`" /Fo`"$here\bin\\`" /link `"$root\thirdparty\nvapi\amd64\nvapi64.lib`""
$bat = "$here\bin\build.bat"
Set-Content -Encoding ascii $bat (@("@echo off", "call `"$vcvars`" >nul") + ($cmds | % { "$_ || exit /b 1" }))
cmd /c $bat
Copy-Item "$root\build\samples\bin\d3d12\Release\dxcompiler.dll", "$root\build\samples\bin\d3d12\Release\dxil.dll" "$here\bin\" -Force
