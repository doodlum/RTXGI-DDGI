# Voxel probe ray variants against hardware ray tracing: probe trace time (frame 900's log line) and the image at
# frame 990 (indirect light shown) against the reference's, whole and over two regions (the near pillar, the floor
# around the emissive cube). Each case: a name, a config, env vars ("NAME=value;...").
#   voxsuite.ps1 -Out <dir> [-Cases name,name] [-Walk]
# Shader defaults (SoftwareRayGen.hlsl, include/SWVoxel.hlsl): back faces by the side of the plane the ray's origin is
# on, 1.5 voxels behind (BACK_MODE 1, BEHIND); a voxel hit's
# shadow rays from 2 voxels out (SHADOW_SKIP); conservative build (THIN 0); start voxel hit only crossing its plane from in front (SKIP_ORIGIN 2); each hit's own sun shadow ray (SUN 0)
param([Parameter(Mandatory)] [string] $Out, [string[]] $Cases = @(), [switch] $Walk, [switch] $World, [switch] $Freeze)
# -Freeze: the scene posed as frame 990 throughout (its moving cube still), every case scored also against the path traced
# reference's indirect light (case ptref)
# -World: the cases on x-w-200k (100 Sponzas, 200,000 boxes, 0.5% moving) in place of Sponza
$worldConfig = @{ 'dxr-cas' = 'w-200k-dxr'; 's-lod' = 'w-200k'; 'vox' = 'w-200k-vox'; 'pt-ref' = 'w-200k-pt' }
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$all = [ordered]@{
    'dxr'                = @('dxr-cas', '')
    'ptref'              = @('pt-ref', 'RTXGI_PT_INDIRECT=1')
    'src'                = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1')
    'src-nobounce'       = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_BOUNCE=0')
    'src-s5'             = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_SPACING=0.5')
    'src-px8'            = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_PX=8')
    'src-k1'             = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_SKIP=1')
    'src-st1'            = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_STRIDE=1')
    'src-st4'            = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_STRIDE=4')
    'src-st2'            = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_STRIDE=2')
    'src-nolists'        = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_LISTS=0')
    'src-nogsum'         = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_GATHER_SUM=0')
    'src-bn2'            = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_BOUNCE=2')
    't-ptref'            = @('pt-ref', 'RTXGI_PT_INDIRECT=1;RTXGI_CAMERA_POSE=-0.531134 1.30116 -3.42892 96.5188 19.0756')
    't-ddgi'             = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_CAMERA_POSE=-0.531134 1.30116 -3.42892 96.5188 19.0756')
    't-src'              = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_CAMERA_POSE=-0.531134 1.30116 -3.42892 96.5188 19.0756;RTXGI_SRC=1')
    't-unk0'             = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_CAMERA_POSE=-0.531134 1.30116 -3.42892 96.5188 19.0756;RTXGI_SRC=1;RTXGI_SRC_UNKNOWN=0')
    't-pl0'              = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_CAMERA_POSE=-0.531134 1.30116 -3.42892 96.5188 19.0756;RTXGI_SRC=1;RTXGI_SRC_PLANE=0')
    't-bn0'              = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_CAMERA_POSE=-0.531134 1.30116 -3.42892 96.5188 19.0756;RTXGI_SRC=1;RTXGI_SRC_BOUNCE=0')
    'g-sum'              = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SRC=1')
    'g-old'              = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SRC=1;RTXGI_SRC_GATHER_SUM=0')
    'n-src'              = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SRC=1')
    'n-ddgi'             = @('vox', 'RTXGI_SW_VOXEL_DIV=16')
    'm-src'              = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1')
    'm-ddgi'             = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1')
    'p-on'               = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1')
    'p-off'              = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_PLANE=0')
    'p-v04'              = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_PLANE_VAR=0.04')
    'y-on'               = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1')
    'y-off'              = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_YOUNG_MAX=0')
    'h-n32d4'            = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1')
    'h-n10'              = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_NMAX=10;RTXGI_SRC_DECAY=0')
    'h-n10d4'            = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_NMAX=10')
    'h-n16d4'            = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_NMAX=16')
    'z-l35'              = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_L0=0.35')
    'z-l25'              = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_L0=0.25')
    'z-l5s42'            = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_L0=0.5;RTXGI_SRC_SPACING=0.42')
    'y-l75'              = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_L0=0.75')
    'y-l5'               = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_L0=0.5')
    'y-l1px24'           = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_L0=1.0;RTXGI_SRC_PX=24')
    'y-l75px24'          = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_L0=0.75;RTXGI_SRC_PX=24')
    'y-l1nc5'            = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_L0=1.0;RTXGI_SRC_NC=5')
    'x-n64'              = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_NMAX=64')
    'x-px24'             = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_PX=24')
    'x-l2'               = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_L0=2.0')
    'x-s42'              = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_SPACING=0.42')
    'x-s25'              = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_SPACING=0.25')
    'x-l1'               = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_L0=1.0')
    'src-dbg'            = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_DEBUG=1')
    'src-c256'           = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_CLAMP=256')
    'src-bn2-l4'         = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_BOUNCE=2;RTXGI_SRC_BOUNCE_LODS=4')
    'src-bn2-tri'        = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_BOUNCE=2;RTXGI_SW_VOXEL_HYBRID=6')
    'src-s35'            = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_SPACING=0.35;RTXGI_SRC_NC=4')
    'src-s5nc4'          = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_SPACING=0.5;RTXGI_SRC_NC=4')
    'src-px24'           = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_PX=24')
    'src-px24-h15'       = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_PX=24;RTXGI_SRC_H0=15')
    'src-nc4'            = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_NC=4')
    'src-l2'             = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_L0=2')
    'src-agg'            = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_AGG=1')
    'src-tri'            = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SW_VOXEL_HYBRID=6')
    'src-b0'             = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_BUDGET=0;RTXGI_SRC_COHERENT=0')
    'src-b2'             = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_BUDGET=2')
    'src-incoh-b4'       = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_COHERENT=0')
    'src-incoh'          = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_COHERENT=0;RTXGI_SRC_BUDGET=0')
    'src-sun'            = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SW_VOXEL_SUN=1;RTXGI_SW_VOXEL_SUN_SWEEP=1')
    'src-p7'            = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_PROFILE=7')
    'src-p4'            = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_SEG_LEVEL=0;RTXGI_SRC_PROFILE=4')
    'src-p2'            = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_PROFILE=2')
    'src-p1'            = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_PROFILE=1')
    'src-seg0'           = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_SEG_LEVEL=0')
    'src-skip1'          = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_SEG_SKIP=1')
    'src-skip2'          = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_SEG_SKIP=2')
    'src-k2'             = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_SKIP=2')
    'src-k4'             = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_SKIP=4')
    'src-k24'            = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SRC_SKIP=24')
    'src-nosun'          = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SRC=1;RTXGI_SW_PROFILE=1')
    'lod'                = @('s-lod', '')
    'vox8'               = @('vox', 'RTXGI_SW_VOXEL_DIV=8')
    'vox16'              = @('vox', 'RTXGI_SW_VOXEL_DIV=16')
    'vox16-so2'          = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SKIP_ORIGIN=2')
    'vox16-thin'         = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_THIN=1')
    'vox16-thin-so2'     = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_THIN=1;RTXGI_SW_VOXEL_SKIP_ORIGIN=2')
    'vox8-thin-so2'      = @('vox', 'RTXGI_SW_VOXEL_DIV=8;RTXGI_SW_VOXEL_THIN=1;RTXGI_SW_VOXEL_SKIP_ORIGIN=2')
    'vox16-thin-so2-p25' = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_THIN=1;RTXGI_SW_VOXEL_SKIP_ORIGIN=2;RTXGI_SW_VOXEL_PLANES=0.25')
    'vox16-noback'       = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_BACK_MODE=2')
    'vox16-nosun'        = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SUN=0')
    'vox16-thin-so2-nosun' = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_THIN=1;RTXGI_SW_VOXEL_SKIP_ORIGIN=2;RTXGI_SW_VOXEL_SUN=0')
    'vox16-cone4'        = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_CONE_K=4')
    'vox16-rebuild'      = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_REBUILD=1')
    'hyb1'               = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_HYBRID=1')
    'hyb2'               = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_HYBRID=2')
    'hyb1-vox8'          = @('vox', 'RTXGI_SW_VOXEL_DIV=8;RTXGI_SW_VOXEL_HYBRID=1')
    'vox16-cells'        = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_CELLS=1')
    'hyb1-vox8-cells'    = @('vox', 'RTXGI_SW_VOXEL_DIV=8;RTXGI_SW_VOXEL_HYBRID=1;RTXGI_SW_VOXEL_CELLS=1')
    'vox16-op'           = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SPLAT=1')
    'vox16-rect'         = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SPLAT=2')
    'vox16-gauss'        = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SPLAT=3')
    'vox8-op'            = @('vox', 'RTXGI_SW_VOXEL_DIV=8;RTXGI_SW_VOXEL_SPLAT=1')
    'vox8-rect'          = @('vox', 'RTXGI_SW_VOXEL_DIV=8;RTXGI_SW_VOXEL_SPLAT=2')
    'vox8-gauss'         = @('vox', 'RTXGI_SW_VOXEL_DIV=8;RTXGI_SW_VOXEL_SPLAT=3')
    'hyb1-vox8-op'       = @('vox', 'RTXGI_SW_VOXEL_DIV=8;RTXGI_SW_VOXEL_HYBRID=1;RTXGI_SW_VOXEL_SPLAT=1')
    'hyb1-vox8-rect'     = @('vox', 'RTXGI_SW_VOXEL_DIV=8;RTXGI_SW_VOXEL_HYBRID=1;RTXGI_SW_VOXEL_SPLAT=2')
    'hyb1-vox8-gauss'    = @('vox', 'RTXGI_SW_VOXEL_DIV=8;RTXGI_SW_VOXEL_HYBRID=1;RTXGI_SW_VOXEL_SPLAT=3')
    'vox16-rect-sun'     = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SPLAT=2;RTXGI_SW_VOXEL_SUN=1')
    'vox16-gauss-sun'    = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SPLAT=3;RTXGI_SW_VOXEL_SUN=1')
    'c0-truth'           = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SW_VOXEL_HYBRID=1;RTXGI_TRACE_REPEAT=0;RTXGI_SW_C0_TEST=7')
    'c0-sort'            = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_TRACE_REPEAT=0;RTXGI_SW_C0_TEST=1;RTXGI_SW_C0_SKIP=1')
    'c0-setup'           = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_TRACE_REPEAT=0;RTXGI_SW_C0_TEST=2;RTXGI_SW_C0_SKIP=2')
    'c0-sweep'           = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_TRACE_REPEAT=0;RTXGI_SW_C0_TEST=1')
    'c0-march'           = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_TRACE_REPEAT=0;RTXGI_SW_C0_TEST=2')
    'c0-both'            = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_TRACE_REPEAT=0;RTXGI_SW_C0_TEST=3')
    'vox16-cells-so1'    = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_CELLS=1;RTXGI_SW_VOXEL_SKIP_ORIGIN=1')
    'vox16-cells-thin'   = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_CELLS=1;RTXGI_SW_VOXEL_THIN=1')
    'vox16-sunfull'      = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SUN=1;RTXGI_SW_VOXEL_SUN_FULL=1')
    'vox16-sun'          = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SUN=1')
    'vox16-sunsweep'     = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SUN=1;RTXGI_SW_VOXEL_SUN_SWEEP=1')
    'sw-l1'              = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SW_SWEEP_LEVELS=1')
    'sw-p9'              = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_TRACE_REPEAT=0;RTXGI_SW_SWEEP_PROFILE=9')
    'sw-p25'             = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_TRACE_REPEAT=0;RTXGI_SW_SWEEP_PROFILE=25')
    'sweep-b1'           = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SW_SWEEP_BATCH=1')
    'sweep-b8'           = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SW_SWEEP_BATCH=8')
    'sweep-b16'          = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SW_SWEEP_BATCH=16')
    'vox16-sweep-thin'   = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_SW_SWEEP_THICK=0')
    'sw-p1'              = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_TRACE_REPEAT=0;RTXGI_SW_SWEEP_PROFILE=1')
    'sw-p2'              = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_TRACE_REPEAT=0;RTXGI_SW_SWEEP_PROFILE=2')
    'sw-p5'              = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_TRACE_REPEAT=0;RTXGI_SW_SWEEP_PROFILE=5')
    'sw-p7'              = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_TRACE_REPEAT=0;RTXGI_SW_SWEEP_PROFILE=7')
    'vox16-sweeponly'    = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1;RTXGI_TRACE_REPEAT=0')
    'vox16-notrace'      = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_TRACE_REPEAT=0')
    'vox16-sweep'        = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SWEEP=1')
    'vox8-sweep'         = @('vox', 'RTXGI_SW_VOXEL_DIV=8;RTXGI_SW_VOXEL_SWEEP=1')
    'vox16-cells-sweep'  = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_CELLS=1;RTXGI_SW_VOXEL_SWEEP=1')
    'vox16-bgs2'         = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_BGAUSS=2;RTXGI_SW_VOXEL_BGAUSS_SUB=2')
    'vox16-bgs1all'      = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_BGAUSS=1;RTXGI_SW_VOXEL_BGAUSS_SUB=2')
    'vox16-bg1all'       = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_BGAUSS=1')
    'vox16-bgs2-g'       = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_BGAUSS=2;RTXGI_SW_VOXEL_BGAUSS_SUB=2;RTXGI_SW_VOXEL_BGAUSS_MODE=2')
    'hyb1-vox8-cells-bgs2' = @('vox', 'RTXGI_SW_VOXEL_DIV=8;RTXGI_SW_VOXEL_HYBRID=1;RTXGI_SW_VOXEL_CELLS=1;RTXGI_SW_VOXEL_BGAUSS=2;RTXGI_SW_VOXEL_BGAUSS_SUB=2')
    'hyb1-vox8-cells-bgs3' = @('vox', 'RTXGI_SW_VOXEL_DIV=8;RTXGI_SW_VOXEL_HYBRID=1;RTXGI_SW_VOXEL_CELLS=1;RTXGI_SW_VOXEL_BGAUSS=3;RTXGI_SW_VOXEL_BGAUSS_SUB=2')
    'hyb1-vox8-cells-aoms' = @('vox', 'RTXGI_SW_VOXEL_DIV=8;RTXGI_SW_VOXEL_HYBRID=1;RTXGI_SW_VOXEL_CELLS=1;RTXGI_SW_VOXEL_OCC=3')
    'hyb1-vox8-cells-op'   = @('vox', 'RTXGI_SW_VOXEL_DIV=8;RTXGI_SW_VOXEL_HYBRID=1;RTXGI_SW_VOXEL_CELLS=1;RTXGI_SW_VOXEL_SPLAT=1')
    'hyb1-vox8-cells-bg3'  = @('vox', 'RTXGI_SW_VOXEL_DIV=8;RTXGI_SW_VOXEL_HYBRID=1;RTXGI_SW_VOXEL_CELLS=1;RTXGI_SW_VOXEL_BGAUSS=3')
    'hyb1-vox8-cells-bg2'  = @('vox', 'RTXGI_SW_VOXEL_DIV=8;RTXGI_SW_VOXEL_HYBRID=1;RTXGI_SW_VOXEL_CELLS=1;RTXGI_SW_VOXEL_BGAUSS=2')
    'hyb1-vox8-cells-best' = @('vox', 'RTXGI_SW_VOXEL_DIV=8;RTXGI_SW_VOXEL_HYBRID=1;RTXGI_SW_VOXEL_CELLS=1;RTXGI_SW_VOXEL_OCC=3;RTXGI_SW_VOXEL_BGAUSS=3')
    'vox16-op-ao'        = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SPLAT=1;RTXGI_SW_VOXEL_OCC=1')
    'vox16-op-ms'        = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SPLAT=1;RTXGI_SW_VOXEL_OCC=2')
    'vox16-bg4'          = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_BGAUSS=4;RTXGI_SW_VOXEL_BGAUSS_MODE=1')
    'vox16-bg3'          = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_BGAUSS=3;RTXGI_SW_VOXEL_BGAUSS_MODE=1')
    'vox16-rect-edge'    = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SPLAT=2;RTXGI_SW_VOXEL_EDGES=1')
    'vox16-gauss-edge'   = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SPLAT=3;RTXGI_SW_VOXEL_EDGES=1')
    'vox16-ao'           = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_OCC=1')
    'vox16-ms'           = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_OCC=2')
    'vox16-aoms'         = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_OCC=3')
    'vox16-ao05'         = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_OCC=3;RTXGI_SW_VOXEL_OCC_STRENGTH=0.5')
    'hyb1-vox8-aoms'     = @('vox', 'RTXGI_SW_VOXEL_DIV=8;RTXGI_SW_VOXEL_HYBRID=1;RTXGI_SW_VOXEL_OCC=3')
    'vox16-bg1'          = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_BGAUSS=2;RTXGI_SW_VOXEL_BGAUSS_MODE=1')
    'vox16-bg2'          = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_BGAUSS=2;RTXGI_SW_VOXEL_BGAUSS_MODE=2')
    'vox16-gauss-bg2'    = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_SPLAT=3;RTXGI_SW_VOXEL_BGAUSS=2;RTXGI_SW_VOXEL_BGAUSS_MODE=2')
    'hyb1-vox8-bg1'      = @('vox', 'RTXGI_SW_VOXEL_DIV=8;RTXGI_SW_VOXEL_HYBRID=1;RTXGI_SW_VOXEL_BGAUSS=3;RTXGI_SW_VOXEL_BGAUSS_MODE=1')
    'vox16-beh05'        = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_BEHIND=0.5')
    'vox16-mode0'        = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_BACK_MODE=0')
    'vox16-fat'          = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_THIN=0')
    'vox16-fat-so1'      = @('vox', 'RTXGI_SW_VOXEL_DIV=16;RTXGI_SW_VOXEL_THIN=0;RTXGI_SW_VOXEL_SKIP_ORIGIN=1')
}
if ($Cases.Count -eq 0) { $Cases = @($all.Keys) }
$walkEnv = if ($Walk) { 'RTXGI_CAMERA_WALK=600;' } else { '' }
if ($Freeze) { $walkEnv += 'RTXGI_FREEZE_FRAME=990;' }
function Clear-CaseEnv { Get-ChildItem env: | Where-Object { $_.Name -like 'RTXGI_SW_VOXEL_*' -or $_.Name -eq 'RTXGI_CAMERA_WALK' -or $_.Name -eq 'RTXGI_TRACE_REPEAT' -or $_.Name -like 'RTXGI_SW_SWEEP_*' -or $_.Name -like 'RTXGI_SW_C0_*' -or $_.Name -like 'RTXGI_SRC*' -or $_.Name -eq 'RTXGI_PT_INDIRECT' -or $_.Name -eq 'RTXGI_FREEZE_FRAME' } | ForEach-Object { Remove-Item "env:$($_.Name)" } }
$results = @()
foreach ($name in $Cases) {
    $case = $all[$name]
    Clear-CaseEnv
    foreach ($kv in ($walkEnv + $case[1]).Split(';')) { if ($kv) { $p = $kv.Split('='); Set-Item "env:$($p[0])" $p[1] } }
    $env:RTXGI_SCREENSHOT_SEQ = '990 1 1'; $env:RTXGI_SHOW_INDIRECT = '1'
    $dir = Join-Path $Out $name
    $config = if ($World) { $worldConfig[$case[0]] } else { $case[0] }
    $status = & "$here\guard.ps1" -Config $config -Frames 1000 -Out $dir
    $line = (Get-Content "$dir\log.txt" | Select-String '^Frame 900:').Line
    $trace = if ($line -match '\[Probe Trace=([0-9.]+)\]') { [double]$Matches[1] } else { -1 }
    $p99 = if ($line -match 'p99 ([0-9.]+)') { [double]$Matches[1] } else { -1 }
    $gpu = if ($line -match '\[Frame=([0-9.]+)\]') { [double]$Matches[1] } else { -1 }
    $builds = if ($line -match 'voxel clipmap: (\d+) level builds') { [int]$Matches[1] } else { 0 }
    $results += [pscustomobject]@{ case = $name; traceMs = $trace; gpuFrameMs = $gpu; frameP99 = $p99; builds = $builds; status = ($status -split ',')[0] }
}
Clear-CaseEnv
Remove-Item env:RTXGI_SHOW_INDIRECT -ErrorAction SilentlyContinue
$ref = Join-Path $Out 'dxr\R-BackBuffer-0.png'
foreach ($r in $results) {
    $img = Join-Path $Out "$($r.case)\R-BackBuffer-0.png"
    if (-not (Test-Path $img)) { continue }
    $r | Add-Member pillar ((& "$here\regionlum.ps1" -Rect 0, 0, 500, 1080 $img).Trim().Split(' ')[0])
    $r | Add-Member glow ((& "$here\regionlum.ps1" -Rect 560, 560, 360, 360 $img).Trim().Split(' ')[0])
    if (Test-Path $ref) { $r | Add-Member diffVsDxr (((& "$here\imgdiff.ps1" -A $ref -B $img) -join ' ') -replace 'mean luminance', 'lum') }
    $pref = Join-Path $Out 'ptref\R-BackBuffer-0.png'
    if (Test-Path $pref) { $r | Add-Member diffVsPT (((& "$here\imgdiff.ps1" -A $pref -B $img) -join ' ') -replace 'mean luminance', 'lum') }
}
$results | Format-Table -AutoSize | Out-String -Width 300
