/*
* cudatrace: phase 0 of the CUDA path (docs/GameIntegration.md, 11.1). Traces one frame's full update probe rays
* through the scene the harness dumped (RTXGI_SW_DUMP=<frame> writes swdump/), on one D3D12 device:
*   - the HLSL kernel (TraceCS.hlsl: include/SWKernel.hlsl, trace only), compiled with dxc cs_6_6 -O3
*   - the CUDA port (SWTrace.cu) as a cubin, launched by NvAPI_D3D12_LaunchCubinShader on the same queue
* each timed by GPU timestamps (median of the repeats), and compares their hits ray by ray.
*
* usage: cudatrace <swdump dir> <cubin> [repeats=10] [group=64]
*/

#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <dxcapi.h>
#include <nvapi.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")

#define CHECK(x) do { HRESULT hr_ = (x); if (FAILED(hr_)) { printf("FAILED 0x%08x: %s (line %d)\n", (unsigned)hr_, #x, __LINE__); exit(1); } } while (0)

static std::vector<uint8_t> ReadFile(const std::string& path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in) { printf("cannot read %s\n", path.c_str()); exit(1); }
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

struct Volume { float origin[3], spacing[3]; int counts[3]; int rays; float maxDist; };

// DDGI's ray directions: a spherical Fibonacci set, turned by one random rotation (RTXGI does one a frame)
static std::vector<float> MakeRays(const std::vector<Volume>& volumes, unsigned seed)
{
    std::mt19937 rng(seed);
    std::uniform_real_distribution<float> uni(0.f, 1.f);
    // A random rotation: a uniform quaternion
    const float u1 = uni(rng), u2 = uni(rng), u3 = uni(rng);
    const float qx = sqrtf(1 - u1) * sinf(6.2831853f * u2), qy = sqrtf(1 - u1) * cosf(6.2831853f * u2), qz = sqrtf(u1) * sinf(6.2831853f * u3), qw = sqrtf(u1) * cosf(6.2831853f * u3);
    const float R[3][3] = {
        { 1 - 2 * (qy * qy + qz * qz), 2 * (qx * qy - qz * qw), 2 * (qx * qz + qy * qw) },
        { 2 * (qx * qy + qz * qw), 1 - 2 * (qx * qx + qz * qz), 2 * (qy * qz - qx * qw) },
        { 2 * (qx * qz - qy * qw), 2 * (qy * qz + qx * qw), 1 - 2 * (qx * qx + qy * qy) } };
    std::vector<float> rays;
    for (const Volume& v : volumes)
    {
        for (int z = 0; z < v.counts[2]; z++) for (int y = 0; y < v.counts[1]; y++) for (int x = 0; x < v.counts[0]; x++)
        {
            const float p[3] = { v.origin[0] + v.spacing[0] * (x - (v.counts[0] - 1) * 0.5f), v.origin[1] + v.spacing[1] * (y - (v.counts[1] - 1) * 0.5f), v.origin[2] + v.spacing[2] * (z - (v.counts[2] - 1) * 0.5f) };
            for (int r = 0; r < v.rays; r++)
            {
                const float b = sqrtf(5.f) * 0.5f + 0.5f - 1.f;
                float phi = 6.2831853f * fmodf(r * b, 1.f);
                const float cosT = 1.f - (2.f * r + 1.f) / v.rays, sinT = sqrtf(std::max(0.f, 1.f - cosT * cosT));
                const float d0[3] = { cosf(phi) * sinT, sinf(phi) * sinT, cosT };
                const float d[3] = { R[0][0] * d0[0] + R[0][1] * d0[1] + R[0][2] * d0[2], R[1][0] * d0[0] + R[1][1] * d0[1] + R[1][2] * d0[2], R[2][0] * d0[0] + R[2][1] * d0[1] + R[2][2] * d0[2] };
                rays.insert(rays.end(), { p[0], p[1], p[2], 0.f, d[0], d[1], d[2], v.maxDist });
            }
        }
    }
    return rays;
}

struct Params // as in SWTrace.cu
{
    uint64_t top, nodes, tris, attr, rays, hits, counter;
    uint32_t rayCount, anyHit;
};

static ID3D12Device* g_device = nullptr;

static ID3D12Resource* MakeBuffer(UINT64 size, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_STATES state, bool uav)
{
    D3D12_HEAP_PROPERTIES hp = {}; hp.Type = heap;
    D3D12_RESOURCE_DESC d = {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; d.Width = std::max<UINT64>(size, 256); d.Height = 1; d.DepthOrArraySize = 1; d.MipLevels = 1;
    d.SampleDesc.Count = 1; d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; d.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
    ID3D12Resource* r = nullptr;
    CHECK(g_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r)));
    return r;
}

struct Gpu
{
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    UINT64 value = 0;
    HANDLE event = nullptr;
    void Submit()
    {
        CHECK(list->Close());
        ID3D12CommandList* lists[] = { list };
        queue->ExecuteCommandLists(1, lists);
        CHECK(queue->Signal(fence, ++value));
        CHECK(fence->SetEventOnCompletion(value, event));
        WaitForSingleObject(event, INFINITE);
        CHECK(alloc->Reset());
        CHECK(list->Reset(alloc, nullptr));
    }
};

static void Barrier(ID3D12GraphicsCommandList* list, ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b)
{
    D3D12_RESOURCE_BARRIER br = {};
    br.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; br.Transition.pResource = r; br.Transition.StateBefore = a; br.Transition.StateAfter = b;
    br.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    list->ResourceBarrier(1, &br);
}
static void UavBarrier(ID3D12GraphicsCommandList* list)
{
    D3D12_RESOURCE_BARRIER br = {}; br.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    list->ResourceBarrier(1, &br);
}

static ID3D12Resource* Upload(Gpu& gpu, const void* data, size_t size, bool uav, D3D12_RESOURCE_STATES finalState)
{
    ID3D12Resource* buf = MakeBuffer(size, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST, uav);
    ID3D12Resource* up = MakeBuffer(size, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, false);
    void* p = nullptr; D3D12_RANGE none = { 0, 0 };
    CHECK(up->Map(0, &none, &p)); memcpy(p, data, size); up->Unmap(0, nullptr);
    gpu.list->CopyBufferRegion(buf, 0, up, 0, size);
    Barrier(gpu.list, buf, D3D12_RESOURCE_STATE_COPY_DEST, finalState);
    gpu.Submit();
    up->Release();
    return buf;
}

static std::vector<uint32_t> Download(Gpu& gpu, ID3D12Resource* buf, size_t size, D3D12_RESOURCE_STATES state)
{
    ID3D12Resource* rb = MakeBuffer(size, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, false);
    Barrier(gpu.list, buf, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    gpu.list->CopyBufferRegion(rb, 0, buf, 0, size);
    Barrier(gpu.list, buf, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
    gpu.Submit();
    std::vector<uint32_t> out(size / 4);
    void* p = nullptr; D3D12_RANGE range = { 0, size };
    CHECK(rb->Map(0, &range, &p)); memcpy(out.data(), p, size); D3D12_RANGE none = { 0, 0 }; rb->Unmap(0, &none);
    rb->Release();
    return out;
}

static double Median(std::vector<double> v) { std::sort(v.begin(), v.end()); return v.empty() ? 0.0 : v[v.size() / 2]; }

int main(int argc, char** argv)
{
    if (argc < 3) { printf("usage: cudatrace <swdump dir> <cubin> [repeats=10] [group=64]\n"); return 1; }
    const std::string dir = argv[1];
    const int repeats = argc > 3 ? atoi(argv[3]) : 10;
    const int group = argc > 4 ? atoi(argv[4]) : 64;

    // The scene and the rays
    const std::vector<uint8_t> top = ReadFile(dir + "/top.bin"), nodes = ReadFile(dir + "/nodes.bin"), tris = ReadFile(dir + "/tris.bin"), attr = ReadFile(dir + "/attr.bin");
    const std::vector<uint8_t> cubin = ReadFile(argv[2]);
    std::vector<Volume> volumes;
    {
        std::ifstream in(dir + "/probes.txt");
        std::string line;
        while (std::getline(in, line))
        {
            std::istringstream s(line); std::string kind; s >> kind;
            if (kind != "volume") continue;
            Volume v; int scroll = 0;
            s >> v.origin[0] >> v.origin[1] >> v.origin[2] >> v.spacing[0] >> v.spacing[1] >> v.spacing[2] >> v.counts[0] >> v.counts[1] >> v.counts[2] >> v.rays >> v.maxDist >> scroll;
            volumes.push_back(v);
        }
    }
    const std::vector<float> rays = MakeRays(volumes, 1234);
    const uint32_t rayCount = static_cast<uint32_t>(rays.size() / 8);
    printf("scene: top %zu, nodes %zu, tris %zu, attr %zu bytes; %zu volumes, %u rays\n", top.size(), nodes.size(), tris.size(), attr.size(), volumes.size(), rayCount);

    // The device: the first hardware adapter
    IDXGIFactory6* factory = nullptr; CHECK(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)));
    IDXGIAdapter1* adapter = nullptr;
    CHECK(factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)));
    DXGI_ADAPTER_DESC1 ad; adapter->GetDesc1(&ad);
    printf("adapter: %ls\n", ad.Description);
    CHECK(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&g_device)));
    if (NvAPI_Initialize() != NVAPI_OK) { printf("NvAPI_Initialize failed\n"); return 1; }

    Gpu gpu;
    D3D12_COMMAND_QUEUE_DESC qd = {}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    CHECK(g_device->CreateCommandQueue(&qd, IID_PPV_ARGS(&gpu.queue)));
    CHECK(g_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&gpu.alloc)));
    CHECK(g_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, gpu.alloc, nullptr, IID_PPV_ARGS(&gpu.list)));
    CHECK(g_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gpu.fence)));
    gpu.event = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    UINT64 freq = 0; CHECK(gpu.queue->GetTimestampFrequency(&freq));

    const D3D12_RESOURCE_STATES SRV = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, UAV = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    ID3D12Resource* bTop = Upload(gpu, top.data(), top.size(), false, SRV);
    ID3D12Resource* bNodes = Upload(gpu, nodes.data(), nodes.size(), false, SRV);
    ID3D12Resource* bTris = Upload(gpu, tris.data(), tris.size(), false, SRV);
    ID3D12Resource* bAttr = Upload(gpu, attr.data(), attr.size(), false, SRV);
    ID3D12Resource* bRays = Upload(gpu, rays.data(), rays.size() * 4, false, SRV);
    const size_t hitBytes = static_cast<size_t>(rayCount) * 16;
    ID3D12Resource* bHits = MakeBuffer(hitBytes, D3D12_HEAP_TYPE_DEFAULT, UAV, true);
    const uint32_t zeros[64] = {};
    ID3D12Resource* bCounter = Upload(gpu, zeros, sizeof(zeros), true, UAV);
    ID3D12Resource* bZero = Upload(gpu, zeros, sizeof(zeros), false, D3D12_RESOURCE_STATE_COPY_SOURCE);

    // The HLSL kernel: dxc as the harness runs it
    ID3D12PipelineState* psos[3] = {}; ID3D12RootSignature* rootSig = nullptr;
    {
        HMODULE dxcDll = LoadLibraryA("dxcompiler.dll");
        if (!dxcDll) { printf("dxcompiler.dll not found (run from a folder that has it, or put it on PATH)\n"); return 1; }
        auto create = reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(dxcDll, "DxcCreateInstance"));
        IDxcUtils* utils = nullptr; IDxcCompiler3* compiler = nullptr;
        CHECK(create(CLSID_DxcUtils, IID_PPV_ARGS(&utils)));
        CHECK(create(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler)));
        IDxcIncludeHandler* include = nullptr; CHECK(utils->CreateDefaultIncludeHandler(&include));
        const std::string src = std::string(SOURCE_DIR) + "/TraceCS.hlsl";
        const std::vector<uint8_t> text = ReadFile(src);
        DxcBuffer buf = { text.data(), text.size(), DXC_CP_UTF8 };
        const std::wstring inc = std::wstring(L"-I") + std::wstring(SOURCE_DIR_W) + L"/../../shaders/include";
        const std::wstring groupDef = L"-DGROUP=" + std::to_wstring(group);
        IDxcBlob* code[3] = {};
        for (int persistent = 0; persistent < 3; persistent++)
        {
            LPCWSTR args[] = { L"-T", L"cs_6_6", L"-E", L"CS", L"-O3", L"-HV", L"2021", inc.c_str(), groupDef.c_str(), L"-DHLSL", persistent == 2 ? L"-DPERSISTENT=2" : persistent ? L"-DPERSISTENT=1" : L"-DPERSISTENT=0" };
            IDxcResult* result = nullptr;
            CHECK(compiler->Compile(&buf, args, _countof(args), include, IID_PPV_ARGS(&result)));
            HRESULT status; result->GetStatus(&status);
            IDxcBlobUtf8* errors = nullptr; result->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&errors), nullptr);
            if (errors && errors->GetStringLength()) printf("dxc: %s\n", errors->GetStringPointer());
            if (FAILED(status)) return 1;
            CHECK(result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&code[persistent]), nullptr));
        }

        D3D12_ROOT_PARAMETER rp[8] = {};
        rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; rp[0].Constants.Num32BitValues = 4; rp[0].Constants.ShaderRegister = 0;
        for (int i = 0; i < 5; i++) { rp[1 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; rp[1 + i].Descriptor.ShaderRegister = i; }
        rp[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV; rp[6].Descriptor.ShaderRegister = 0;
        rp[7].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV; rp[7].Descriptor.ShaderRegister = 1;
        D3D12_ROOT_SIGNATURE_DESC rsd = {}; rsd.NumParameters = 8; rsd.pParameters = rp;
        ID3DBlob* blob = nullptr; ID3DBlob* err = nullptr;
        CHECK(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err));
        CHECK(g_device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&rootSig)));
        for (int i = 0; i < 3; i++)
        {
            D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {}; pd.pRootSignature = rootSig; pd.CS = { code[i]->GetBufferPointer(), code[i]->GetBufferSize() };
            CHECK(g_device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&psos[i])));
        }
    }

    // The CUDA kernels, through NVAPI
    NVDX_ObjectHandle cuSimple = nullptr, cuPersistent = nullptr;
    {
        NvAPI_Status s1 = NvAPI_D3D12_CreateCubinComputeShaderWithName(g_device, cubin.data(), static_cast<NvU32>(cubin.size()), group, 1, 1, "SWTraceSimple", &cuSimple);
        NvAPI_Status s2 = NvAPI_D3D12_CreateCubinComputeShaderWithName(g_device, cubin.data(), static_cast<NvU32>(cubin.size()), group, 1, 1, "SWTracePersistent", &cuPersistent);
        printf("cubin create: simple %d, persistent %d (0 is NVAPI_OK)\n", s1, s2);
        if (s1 != NVAPI_OK) cuSimple = nullptr;
        if (s2 != NVAPI_OK) cuPersistent = nullptr;
    }

    // Timestamps
    const UINT maxQueries = 1024;
    ID3D12QueryHeap* qh = nullptr;
    { D3D12_QUERY_HEAP_DESC d = {}; d.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP; d.Count = maxQueries; CHECK(g_device->CreateQueryHeap(&d, IID_PPV_ARGS(&qh))); }
    ID3D12Resource* qrb = MakeBuffer(maxQueries * 8, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, false);

    Params params = {};
    params.top = bTop->GetGPUVirtualAddress(); params.nodes = bNodes->GetGPUVirtualAddress(); params.tris = bTris->GetGPUVirtualAddress();
    params.attr = bAttr->GetGPUVirtualAddress(); params.rays = bRays->GetGPUVirtualAddress(); params.hits = bHits->GetGPUVirtualAddress();
    params.counter = bCounter->GetGPUVirtualAddress(); params.rayCount = rayCount;

    const UINT groups = (rayCount + group - 1) / group;
    const UINT groupsX = std::min<UINT>(groups, 1024), groupsY = (groups + groupsX - 1) / groupsX;
    const UINT persistentBlocks = 76 * 32; // the RTX 4080's 76 SMs, enough blocks to fill them (extra ones find no rays)

    enum Kernel { HLSL = 0, HLSL_PERSISTENT = 1, HLSL_ATOMIC = 2, CUDA_SIMPLE = 3, CUDA_PERSISTENT = 4 };
    const char* names[5] = { "HLSL (dxc cs_6_6)", "HLSL persistent", "HLSL per-thread atomic", "CUDA simple", "CUDA persistent" };
    auto resetCounter = [&]()
    {
        Barrier(gpu.list, bCounter, UAV, D3D12_RESOURCE_STATE_COPY_DEST);
        gpu.list->CopyBufferRegion(bCounter, 0, bZero, 0, 256);
        Barrier(gpu.list, bCounter, D3D12_RESOURCE_STATE_COPY_DEST, UAV);
    };

    auto record = [&](int kernel, uint32_t anyHit)
    {
        if (kernel <= HLSL_ATOMIC)
        {
            if (kernel != HLSL) resetCounter();
            gpu.list->SetComputeRootSignature(rootSig);
            gpu.list->SetPipelineState(psos[kernel]);
            const uint32_t c[4] = { rayCount, anyHit, groupsX, 0 };
            gpu.list->SetComputeRoot32BitConstants(0, 4, c, 0);
            ID3D12Resource* srvs[5] = { bTop, bNodes, bTris, bAttr, bRays };
            for (int i = 0; i < 5; i++) gpu.list->SetComputeRootShaderResourceView(1 + i, srvs[i]->GetGPUVirtualAddress());
            gpu.list->SetComputeRootUnorderedAccessView(6, bHits->GetGPUVirtualAddress());
            gpu.list->SetComputeRootUnorderedAccessView(7, bCounter->GetGPUVirtualAddress());
            if (kernel == HLSL) gpu.list->Dispatch(groupsX, groupsY, 1);
            else gpu.list->Dispatch(persistentBlocks, 1, 1);
        }
        else
        {
            Params p = params; p.anyHit = anyHit;
            if (kernel == CUDA_PERSISTENT) resetCounter();
            const NvAPI_Status s = NvAPI_D3D12_LaunchCubinShader(static_cast<ID3D12GraphicsCommandList*>(gpu.list), kernel == CUDA_SIMPLE ? cuSimple : cuPersistent,
                kernel == CUDA_SIMPLE ? groups : persistentBlocks, 1, 1, &p, sizeof(p));
            if (s != NVAPI_OK) { printf("launch failed: %d\n", s); exit(1); }
        }
        UavBarrier(gpu.list);
    };

    for (uint32_t anyHit = 0; anyHit < 2; anyHit++)
    {
        printf("\n== %s rays ==\n", anyHit ? "any hit (shadow style)" : "closest hit");
        std::vector<uint32_t> reference;
        for (int kernel = 0; kernel < 5; kernel++)
        {
            if (kernel == CUDA_SIMPLE && !cuSimple) continue;
            if (kernel == CUDA_PERSISTENT && !cuPersistent) continue;
            // Run once (warm), compare with the HLSL hits, then time the repeats
            record(kernel, anyHit);
            gpu.Submit();
            const std::vector<uint32_t> hits = Download(gpu, bHits, hitBytes, UAV);
            if (kernel == HLSL) reference = hits;
            else
            {
                size_t foundDiff = 0, triDiff = 0, tDiff = 0, found = 0;
                for (uint32_t i = 0; i < rayCount; i++)
                {
                    const uint32_t* a = &reference[i * 4]; const uint32_t* b = &hits[i * 4];
                    const bool fa = (a[3] & 1) != 0, fb = (b[3] & 1) != 0;
                    found += fa;
                    if (fa != fb) { foundDiff++; continue; }
                    if (!fa || anyHit) continue;
                    if (a[1] != b[1] || a[2] != b[2]) triDiff++;
                    float ta, tb; memcpy(&ta, &a[0], 4); memcpy(&tb, &b[0], 4);
                    if (fabsf(ta - tb) > 1e-4f * std::max(1.f, fabsf(ta))) tDiff++;
                }
                printf("  %s against HLSL: %zu of %u rays differ in hit/miss, %zu in triangle, %zu in t (HLSL hit %zu)\n", names[kernel], foundDiff, rayCount, triDiff, tDiff, found);
            }
            std::vector<double> ms;
            for (int r = 0; r < repeats; r++)
            {
                gpu.list->EndQuery(qh, D3D12_QUERY_TYPE_TIMESTAMP, 0);
                record(kernel, anyHit);
                gpu.list->EndQuery(qh, D3D12_QUERY_TYPE_TIMESTAMP, 1);
                gpu.list->ResolveQueryData(qh, D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, qrb, 0);
                gpu.Submit();
                uint64_t* t = nullptr; D3D12_RANGE range = { 0, 16 };
                CHECK(qrb->Map(0, &range, reinterpret_cast<void**>(&t)));
                ms.push_back(double(t[1] - t[0]) * 1000.0 / double(freq));
                D3D12_RANGE none = { 0, 0 }; qrb->Unmap(0, &none);
            }
            std::sort(ms.begin(), ms.end());
            printf("  %-20s median %.3f ms (min %.3f, max %.3f) over %d; %.0f Mrays/s\n", names[kernel], Median(ms), ms.front(), ms.back(), repeats, rayCount / Median(ms) / 1000.0);
        }
    }
    return 0;
}
