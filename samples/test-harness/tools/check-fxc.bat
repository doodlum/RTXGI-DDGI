@echo off
rem Compiles the Direct3D 11 path's nine shaders with Microsoft's FXC as cs_5_0, unmodified, and looks in each
rem listing for the feature flags a Direct3D 11.0 device does not have.
rem
rem   tools\check-fxc.bat [output directory]
rem
rem Run from a "Developer Command Prompt" (fxc.exe on the path; it comes with the Windows SDK), or set FXC to its
rem full path first. NOT RUN by the authors of this path: FXC was not available where it was written. What is known
rem is that the same sources compile as cs_5_0 with vkd3d-compiler (tools/check-sm50.sh, with four substitutions)
rem and unmodified as cs_6_0 with DXC. Expect the trace passes to take minutes each (vkd3d takes 46 s a pass).
rem
rem A shader passes when FXC writes it, and its listing has neither of:
rem   "Typed UAV Load Additional Formats"   a load from a multi-channel typed UAV (Direct3D 11.3 and up)
rem   "64 UAV slots"                        more than 8 UAVs (Direct3D 11.1 and up)
rem FXC itself rejects a thread sync in varying flow control, and a load from a typed UAV whose declared type has
rem more than one channel.
setlocal enabledelayedexpansion
set HERE=%~dp0..
set SDK=%HERE%\..\..\rtxgi-sdk
set OUT=%~1
if "%OUT%"=="" set OUT=%TEMP%\check-fxc
if "%FXC%"=="" set FXC=fxc.exe
if not exist "%OUT%" mkdir "%OUT%"
set FAIL=0

set COMMON=/nologo /T cs_5_0 /O1 /I "%SDK%\shaders" /I "%HERE%\shaders" /D HLSL=1 /D RTXGI_COORDINATE_SYSTEM=2
set UPDATE=%COMMON% /D RTXGI_DDGI_SM50=1 /D RTXGI_DDGI_SM50_SCHEDULE=1 /D RTXGI_DDGI_BINDLESS_RESOURCES=0 /D RTXGI_DDGI_SHADER_REFLECTION=1 /D RTXGI_DDGI_USE_SHADER_CONFIG_FILE=0 /D RTXGI_DDGI_RESOURCE_MANAGEMENT=0 /D RTXGI_DDGI_DEBUG_PROBE_INDEXING=0 /D RTXGI_DDGI_DEBUG_OCTAHEDRAL_INDEXING=0 /D RTXGI_DDGI_DEBUG_BORDER_COPY_INDEXING=0 /D RTXGI_PUSH_CONSTS_TYPE=1 /D RTXGI_BINDLESS_TYPE=0
set BLEND=/D RTXGI_DDGI_BLEND_RAYS_PER_PROBE=256 /D RTXGI_DDGI_BLEND_SHARED_MEMORY=1 /D RTXGI_DDGI_BLEND_SCROLL_SHARED_MEMORY=0 /D RTXGI_DDGI_BLEND_UNBIASED=1

for %%P in (0 1 2) do (
    set ARGS=%COMMON% /D SW_TRACE_PASS=%%P
    call :one trace-pass%%P CS "%HERE%\shaders\dx11\ProbeTraceCS_DX11.hlsl"
)
rem (the arguments go by ARGS and not by call's parameters: cmd splits a parameter at "=")
set ARGS=%UPDATE% %BLEND% /D RTXGI_DDGI_BLEND_RADIANCE=1 /D RTXGI_DDGI_PROBE_NUM_TEXELS=8 /D RTXGI_DDGI_PROBE_NUM_INTERIOR_TEXELS=6
call :one blend-irradiance DDGIProbeBlendingCS "%SDK%\shaders\ddgi\ProbeBlendingCS.hlsl"
set ARGS=%UPDATE% %BLEND% /D RTXGI_DDGI_BLEND_RADIANCE=0 /D RTXGI_DDGI_PROBE_NUM_TEXELS=16 /D RTXGI_DDGI_PROBE_NUM_INTERIOR_TEXELS=14
call :one blend-distance DDGIProbeBlendingCS "%SDK%\shaders\ddgi\ProbeBlendingCS.hlsl"
set ARGS=%UPDATE%
call :one relocation DDGIProbeRelocationCS "%SDK%\shaders\ddgi\ProbeRelocationCS.hlsl"
call :one relocation-reset DDGIProbeRelocationResetCS "%SDK%\shaders\ddgi\ProbeRelocationCS.hlsl"
call :one classification DDGIProbeClassificationCS "%SDK%\shaders\ddgi\ProbeClassificationCS.hlsl"
call :one classification-reset DDGIProbeClassificationResetCS "%SDK%\shaders\ddgi\ProbeClassificationCS.hlsl"

if %FAIL%==0 (echo ALL NINE PASS) else (echo FAILED: see above and the .log files in %OUT%)
exit /b %FAIL%

:one
rem %1 name, %2 entry point, %3 file; FXC's other arguments in ARGS
set NAME=%1
set ENTRY=%2
set FILE=%3
set T0=%TIME%
if exist "%OUT%\%NAME%.cso" del "%OUT%\%NAME%.cso"
"%FXC%" !ARGS! /E %ENTRY% /Fo "%OUT%\%NAME%.cso" /Fc "%OUT%\%NAME%.asm" %FILE% > "%OUT%\%NAME%.log" 2>&1
if not exist "%OUT%\%NAME%.cso" (
    echo %NAME%: FXC FAILED ^(%T0% to %TIME%^)
    type "%OUT%\%NAME%.log"
    set FAIL=1
    exit /b 0
)
set FLAGS=
findstr /C:"Typed UAV Load Additional Formats" "%OUT%\%NAME%.asm" > nul && set FLAGS=!FLAGS! typed-UAV-load
findstr /C:"64 UAV slots" "%OUT%\%NAME%.asm" > nul && set FLAGS=!FLAGS! 64-UAV-slots
for %%S in ("%OUT%\%NAME%.cso") do set SIZE=%%~zS
if "!FLAGS!"=="" (
    echo %NAME%: cs_5_0 OK, !SIZE! bytes ^(%T0% to %TIME%^)
) else (
    echo %NAME%: compiled, but needs more than Direct3D 11.0:!FLAGS!
    set FAIL=1
)
findstr /C:"warning" "%OUT%\%NAME%.log"
exit /b 0
