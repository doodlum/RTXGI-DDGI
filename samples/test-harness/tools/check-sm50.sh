#!/bin/sh
# Compiles the Direct3D 11 path's shaders as Shader Model 5.0 compute shaders (cs_5_0, DXBC) with vkd3d-compiler:
#   - shaders/dx11/ProbeTraceCS_DX11.hlsl (the probe trace: the software ray tracing kernel and the hit shading), as
#     its three passes: every probe; the prioritised schedule's traced probes; its relit probes
#   - the RTXGI SDK's probe blending (irradiance, distance), relocation and classification shaders under
#     RTXGI_DDGI_SM50 with fixed registers
#
# usage: VKD3D_COMPILER=/path/to/vkd3d-compiler tools/check-sm50.sh [output directory]
#
# This is not FXC. It shows that the code fits Shader Model 5.0 bytecode; FXC has rules of its own (e.g. on loops and
# on thread syncs in flow control) that only FXC checks.
#
# vkd3d-compiler (1.17) has no -I or -D, so each shader is first flattened with the C preprocessor. Substitutions made
# for what vkd3d 1.17 does not implement (none of them a Shader Model 5.0 limit):
#   - firstbithigh and countbits: replaced by functions
#   - a load of a struct from a StructuredBuffer: the buffer is declared as an array in a cbuffer
#   - a cast of 0 to a struct: removed (every field is assigned)
#   - a store to a groupshared array: the blend's groupshared arrays are declared static
set -u
HERE=$(cd "$(dirname "$0")/.." && pwd); SDK=$HERE/../../rtxgi-sdk
OUT=${1:-${TMPDIR:-/tmp}/check-sm50}; V=${VKD3D_COMPILER:-vkd3d-compiler}
mkdir -p "$OUT"; fail=0

cat > "$OUT/shim.hlsl" <<'SHIM'
uint SWKShimFirstBitHigh(uint v) { uint r = 0u; if (v >= 0x10000u) { v >>= 16; r += 16u; } if (v >= 0x100u) { v >>= 8; r += 8u; } if (v >= 0x10u) { v >>= 4; r += 4u; } if (v >= 4u) { v >>= 2; r += 2u; } if (v >= 2u) { r += 1u; } return r; }
uint SWKShimCountBits(uint v) { v = v - ((v >> 1) & 0x55555555u); v = (v & 0x33333333u) + ((v >> 2) & 0x33333333u); return (((v + (v >> 4)) & 0x0F0F0F0Fu) * 0x01010101u) >> 24; }
SHIM

compile() { # name entry
  rm -f "$OUT/$1.dxbc"
  "$V" -x hlsl -b dxbc-tpf -p cs_5_0 -e "$2" -o "$OUT/$1.dxbc" "$OUT/$1.check.hlsl" 2>&1 | grep -v "fixme:" | sort | uniq -c | head -6
  if [ -s "$OUT/$1.dxbc" ]; then echo "$1: cs_5_0 OK, $(wc -c < "$OUT/$1.dxbc" | tr -d ' ') bytes"; else echo "$1: FAILED"; fail=1; fi
}

# The probe trace: every probe, and the two passes of the prioritised schedule
for pass in 0 1 2; do
  name=trace-pass$pass
  cc -E -P -x c -undef -Wno-everything -DHLSL -DRTXGI_COORDINATE_SYSTEM=2 -DSW_TRACE_PASS=$pass "$HERE/shaders/dx11/ProbeTraceCS_DX11.hlsl" -o "$OUT/$name.flat.hlsl" || fail=1
  (cat "$OUT/shim.hlsl"; sed -E 's/firstbithigh\(/SWKShimFirstBitHigh(/g; s/countbits\(/SWKShimCountBits(/g
    s/DDGIVolumeDescGPU output = \(DDGIVolumeDescGPU\)0;/DDGIVolumeDescGPU output;/
    s/^StructuredBuffer<SWLight> +g_Lights +: register\(t6\);/cbuffer CheckLights { SWLight g_Lights[8]; };/
    s/^StructuredBuffer<DDGIVolumeDescGPUPacked> +g_Volumes +: register\(t7\);/cbuffer CheckVolume { DDGIVolumeDescGPUPacked g_Volumes[6]; };/
    s/^StructuredBuffer<SWInstanceTransform> +g_Instances +: register\(t5\);/cbuffer CheckInstances { SWInstanceTransform g_Instances[8]; };/' "$OUT/$name.flat.hlsl") > "$OUT/$name.check.hlsl"
  compile $name CS
done

# The probe updates
update() { # name file entry defines...
  name=$1; file=$2; entry=$3; shift 3
  cc -E -P -x c -undef -Wno-everything -DHLSL -DRTXGI_DDGI_SM50=1 -DRTXGI_DDGI_SM50_SCHEDULE=1 -DRTXGI_DDGI_BINDLESS_RESOURCES=0 \
    -DRTXGI_DDGI_SHADER_REFLECTION=1 -DRTXGI_COORDINATE_SYSTEM=2 -DRTXGI_DDGI_USE_SHADER_CONFIG_FILE=0 -DRTXGI_DDGI_RESOURCE_MANAGEMENT=0 \
    -DRTXGI_DDGI_DEBUG_PROBE_INDEXING=0 -DRTXGI_DDGI_DEBUG_OCTAHEDRAL_INDEXING=0 -DRTXGI_DDGI_DEBUG_BORDER_COPY_INDEXING=0 \
    -DRTXGI_PUSH_CONSTS_TYPE=1 -DRTXGI_BINDLESS_TYPE=0 "$@" "$SDK/shaders/ddgi/$file" -o "$OUT/$name.flat.hlsl" || fail=1
  sed -E 's/^ *groupshared /static /
    s/DDGIVolumeDescGPU output = \(DDGIVolumeDescGPU\)0;/DDGIVolumeDescGPU output;/
    s/^ *StructuredBuffer<DDGIVolumeDescGPUPacked> DDGIVolumes : register\(t0\);/cbuffer CheckVolumes { DDGIVolumeDescGPUPacked DDGIVolumes[1]; };/' "$OUT/$name.flat.hlsl" > "$OUT/$name.check.hlsl"
  compile "$name" "$entry"
}
BLEND="-DRTXGI_DDGI_BLEND_RAYS_PER_PROBE=256 -DRTXGI_DDGI_BLEND_SHARED_MEMORY=1 -DRTXGI_DDGI_BLEND_SCROLL_SHARED_MEMORY=0 -DRTXGI_DDGI_BLEND_UNBIASED=1"
update blend-irradiance ProbeBlendingCS.hlsl DDGIProbeBlendingCS -DRTXGI_DDGI_BLEND_RADIANCE=1 -DRTXGI_DDGI_PROBE_NUM_TEXELS=8 -DRTXGI_DDGI_PROBE_NUM_INTERIOR_TEXELS=6 $BLEND
update blend-distance ProbeBlendingCS.hlsl DDGIProbeBlendingCS -DRTXGI_DDGI_BLEND_RADIANCE=0 -DRTXGI_DDGI_PROBE_NUM_TEXELS=16 -DRTXGI_DDGI_PROBE_NUM_INTERIOR_TEXELS=14 $BLEND
update relocation ProbeRelocationCS.hlsl DDGIProbeRelocationCS
update relocation-reset ProbeRelocationCS.hlsl DDGIProbeRelocationResetCS
update classification ProbeClassificationCS.hlsl DDGIProbeClassificationCS
update classification-reset ProbeClassificationCS.hlsl DDGIProbeClassificationResetCS
exit $fail
