#!/usr/bin/env python3
"""
Writes a copy of the FidelityFX SDK's D3D12 backend (ffx_dx12.cpp) that builds with MinGW-w64 Clang:
D3D12 methods that return a struct (GetDesc, Get*DescriptorHandleForHeapStart) are called through
rtxgi/D3D12Compat.h, whose helpers use the ABI MinGW-w64's headers declare, and PIX capture support
(which needs MSVC's pix3.h) is left out.

usage: patch_ffx_dx12.py <ffx_dx12.cpp> <output .cpp>
"""
import re, sys
src = open(sys.argv[1], encoding='utf-8').read()
calls = {'GetDesc': 'rtxgi::ResourceDesc', 'GetCPUDescriptorHandleForHeapStart': 'rtxgi::HeapStartCPU',
         'GetGPUDescriptorHandleForHeapStart': 'rtxgi::HeapStartGPU'}
obj = r'(const_cast<ID3D12Resource\*>\(pResource\)|[A-Za-z_]\w*(?:->[A-Za-z_]\w*)*)'
src, n = re.subn(obj + r'->(' + '|'.join(calls) + r')\(\)', lambda m: f'{calls[m.group(2)]}({m.group(1)})', src)
assert n >= 50, n
# Two more struct-returning calls: GetResourceAllocationInfo and GetAdapterLuid
for old, new in (('allocInfo = pDevice4->GetResourceAllocationInfo(0, 1, &desc);',
                  'pDevice4->GetResourceAllocationInfo(&allocInfo, 0, 1, &desc);'),
                 ('factory->EnumAdapterByLuid(dev->GetAdapterLuid(), IID_PPV_ARGS(&adapter))',
                  'factory->EnumAdapterByLuid([&] { LUID luid; dev->GetAdapterLuid(&luid); return luid; }(), IID_PPV_ARGS(&adapter))')):
    assert src.count(old) == 1, old
    src = src.replace(old, new)
assert src.count('#define ENABLE_PIX_CAPTURES 1') == 1
src = src.replace('#define ENABLE_PIX_CAPTURES 1', '// ENABLE_PIX_CAPTURES: left out for MinGW-w64 (patch_ffx_dx12.py)')
src = '#include <rtxgi/D3D12Compat.h>\n#line 1 "ffx_dx12.cpp"\n' + src
open(sys.argv[2], 'w', encoding='utf-8').write(src)
print(f'{n} struct-returning calls rewritten')
