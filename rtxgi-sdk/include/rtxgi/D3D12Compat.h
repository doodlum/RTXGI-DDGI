/*
* D3D12 methods that return a struct. MSVC's d3d12.h declares them returning the struct; for other
* Windows compilers (Clang and GCC with MinGW-w64) the headers declare the ABI they really have, with
* the struct written through a pointer. These helpers call either.
*/
#pragma once

#include <d3d12.h>
#include <dxgi1_6.h>
#if defined(__MINGW32__)
#include <dxguids/dxguids.h> // GUIDs for MinGW-w64's __uuidof
#endif

namespace rtxgi
{
#if defined(_MSC_VER) || !defined(_WIN32)
    inline D3D12_CPU_DESCRIPTOR_HANDLE HeapStartCPU(ID3D12DescriptorHeap* heap) { return heap->GetCPUDescriptorHandleForHeapStart(); }
    inline D3D12_GPU_DESCRIPTOR_HANDLE HeapStartGPU(ID3D12DescriptorHeap* heap) { return heap->GetGPUDescriptorHandleForHeapStart(); }
    inline D3D12_RESOURCE_DESC ResourceDesc(ID3D12Resource* resource) { return resource->GetDesc(); }
#else
    inline D3D12_CPU_DESCRIPTOR_HANDLE HeapStartCPU(ID3D12DescriptorHeap* heap) { D3D12_CPU_DESCRIPTOR_HANDLE h; heap->GetCPUDescriptorHandleForHeapStart(&h); return h; }
    inline D3D12_GPU_DESCRIPTOR_HANDLE HeapStartGPU(ID3D12DescriptorHeap* heap) { D3D12_GPU_DESCRIPTOR_HANDLE h; heap->GetGPUDescriptorHandleForHeapStart(&h); return h; }
    inline D3D12_RESOURCE_DESC ResourceDesc(ID3D12Resource* resource) { D3D12_RESOURCE_DESC d; resource->GetDesc(&d); return d; }
#endif
}
