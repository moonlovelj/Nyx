#pragma once

#include <d3d12.h>
#include <dxgi1_4.h>
#include <cstdint>
#include <string>

#pragma warning(push)
#pragma warning(disable: 4100 4127 4189 4324)
#include <D3D12MemAlloc.h>
#pragma warning(pop)

enum class GpuMemoryPool : uint8_t
{
    Default = 0,        // D3D12MA default pools (heapType selects DEFAULT / UPLOAD / READBACK)
    RenderTargets,      // DEFAULT, auto-ramping up to 64 MiB blocks, MSAA_ALWAYS_COMMITTED, NOT_ZEROED, Priority HIGH
    VtResidentTails,    // DEFAULT, ALLOW_ONLY_NON_RT_DS_TEXTURES, auto-ramping up to 64 MiB + committed fallback, MinAlign 64 KiB, NOT_ZEROED, Priority HIGH
    VtPhysicalTilePool, // DEFAULT, ALWAYS_COMMITTED, ALLOW_ONLY_NON_RT_DS_TEXTURES, NOT_ZEROED, Priority NORMAL
    VgGeometryChunks,   // DEFAULT, ALWAYS_COMMITTED, ALLOW_ONLY_BUFFERS, NOT_ZEROED, Priority NORMAL
    Count
};

namespace GpuMemory
{
    struct PoolStats
    {
        uint32_t BlockCount = 0;
        uint32_t AllocationCount = 0;
        uint64_t BlockBytes = 0;
        uint64_t AllocationBytes = 0;
    };

    struct BudgetStats
    {
        PoolStats LocalStats;
        uint64_t LocalUsageBytes = 0;
        uint64_t LocalBudgetBytes = 0;
        PoolStats NonLocalStats;
        uint64_t NonLocalUsageBytes = 0;
        uint64_t NonLocalBudgetBytes = 0;
    };

    struct MemorySnapshot
    {
        BudgetStats Budget;
        PoolStats RenderTargets;
        PoolStats VtResidentTails;
        PoolStats VtPhysicalTilePool;
        PoolStats VgGeometryChunks;
        PoolStats StaticDefault; // Default-pool LOCAL allocations (LocalStats minus the 4 custom pools)
        PoolStats Staging;       // NonLocalStats (UPLOAD + READBACK on discrete GPUs; 0 on UMA)
    };

    // Initializes the D3D12MA allocator and named custom pools.
    // If adapter is null, resolves the DXGI adapter from device->GetAdapterLuid().
    void Initialize(ID3D12Device* device, IDXGIAdapter* adapter = nullptr);
    void Shutdown();

    bool IsInitialized();
    D3D12MA::Allocator* GetAllocator();
    D3D12MA::Pool* GetPool(GpuMemoryPool pool);
    bool IsTightAlignmentSupported();
    void SetCurrentFrameIndex(uint32_t frameIndex);

    // Unified resource allocation helpers. Requires GpuMemory::Initialize() and non-null outputs.
    HRESULT CreateResource(
        ID3D12Device* device,
        const D3D12_RESOURCE_DESC& desc,
        D3D12_RESOURCE_STATES initialState,
        const D3D12_CLEAR_VALUE* clearValue,
        D3D12_HEAP_TYPE heapType,
        GpuMemoryPool pool,
        D3D12MA::ALLOCATION_FLAGS allocFlags,
        D3D12MA::Allocation** outAllocation,
        ID3D12Resource** outResource,
        const wchar_t* debugName = nullptr);

    HRESULT CreateBuffer(
        ID3D12Device* device,
        const D3D12_RESOURCE_DESC& desc,
        D3D12_RESOURCE_STATES initialState,
        D3D12_HEAP_TYPE heapType,
        GpuMemoryPool pool,
        D3D12MA::ALLOCATION_FLAGS allocFlags,
        D3D12MA::Allocation** outAllocation,
        ID3D12Resource** outResource,
        const wchar_t* debugName = nullptr);

    HRESULT CreateTexture(
        ID3D12Device* device,
        const D3D12_RESOURCE_DESC& desc,
        D3D12_RESOURCE_STATES initialState,
        const D3D12_CLEAR_VALUE* clearValue,
        GpuMemoryPool pool,
        D3D12MA::ALLOCATION_FLAGS allocFlags,
        D3D12MA::Allocation** outAllocation,
        ID3D12Resource** outResource,
        const wchar_t* debugName = nullptr);

    HRESULT CreateResource2(
        ID3D12Device* device,
        const D3D12_RESOURCE_DESC1& desc,
        D3D12_RESOURCE_STATES initialState,
        const D3D12_CLEAR_VALUE* clearValue,
        D3D12_HEAP_TYPE heapType,
        GpuMemoryPool pool,
        D3D12MA::ALLOCATION_FLAGS allocFlags,
        D3D12MA::Allocation** outAllocation,
        ID3D12Resource** outResource,
        const wchar_t* debugName = nullptr);

    // Allocates backing heap memory (e.g. for tiled/sparse resources or RenderGraph MemorySlots).
    HRESULT AllocateMemory(
        ID3D12Device* device,
        const D3D12_RESOURCE_ALLOCATION_INFO& allocInfo,
        D3D12_HEAP_TYPE heapType,
        D3D12_HEAP_FLAGS heapFlags,
        GpuMemoryPool pool,
        D3D12MA::ALLOCATION_FLAGS allocFlags,
        D3D12MA::Allocation** outAllocation,
        const wchar_t* debugName = nullptr);

    // Creates a placed resource aliased onto an existing D3D12MA::Allocation (e.g. RenderGraph MemorySlot).
    // Caller owns the returned ID3D12Resource and must release it before releasing 'allocation'.
    HRESULT CreateAliasingResource(
        D3D12MA::Allocation* allocation,
        uint64_t allocationLocalOffset,
        const D3D12_RESOURCE_DESC& desc,
        D3D12_RESOURCE_STATES initialState,
        const D3D12_CLEAR_VALUE* clearValue,
        ID3D12Resource** outResource,
        const wchar_t* debugName = nullptr);

    HRESULT CreateAliasingResource1(
        D3D12MA::Allocation* allocation,
        uint64_t allocationLocalOffset,
        const D3D12_RESOURCE_DESC1& desc,
        D3D12_RESOURCE_STATES initialState,
        const D3D12_CLEAR_VALUE* clearValue,
        ID3D12Resource** outResource,
        const wchar_t* debugName = nullptr);

    // Returns statistics for a custom pool, or for GpuMemoryPool::Default returns Default-pool
    // LOCAL allocations (matching MemorySnapshot::StaticDefault; use GetMemorySnapshot for Staging/NonLocal).
    bool GetPoolStats(GpuMemoryPool pool, PoolStats& outStats);
    bool GetBudgetStats(BudgetStats& outStats);
    bool GetMemorySnapshot(MemorySnapshot& outSnapshot);
    std::wstring BuildStatsJson(bool detailedMap = true);
    bool DumpStatsJson(const std::wstring& filePath, bool detailedMap = true);
}
