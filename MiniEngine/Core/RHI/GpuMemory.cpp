#include "pch.h"
#include "GpuMemory.h"
#include "GraphicsCore.h"

#include <array>
#include <filesystem>
#include <fstream>
#include <string>

using Microsoft::WRL::ComPtr;

namespace GpuMemory
{
    namespace
    {
        constexpr UINT64 kDefaultBlockSizeBytes = 64ull * 1024ull * 1024ull;
        constexpr size_t kPoolCount = static_cast<size_t>(GpuMemoryPool::Count);

        ID3D12Device* s_Device = nullptr;
        ComPtr<D3D12MA::Allocator> s_Allocator;
        std::array<ComPtr<D3D12MA::Pool>, kPoolCount> s_Pools;
        bool s_RenderTargetsAllowsNonRtDs = false;

        size_t PoolIndex(GpuMemoryPool pool)
        {
            return static_cast<size_t>(pool);
        }

        PoolStats ConvertStats(const D3D12MA::Statistics& stats)
        {
            PoolStats result;
            result.BlockCount = stats.BlockCount;
            result.AllocationCount = stats.AllocationCount;
            result.BlockBytes = stats.BlockBytes;
            result.AllocationBytes = stats.AllocationBytes;
            return result;
        }

        uint32_t SaturatingSub(uint32_t a, uint32_t b)
        {
            return (a >= b) ? (a - b) : 0u;
        }

        uint64_t SaturatingSub(uint64_t a, uint64_t b)
        {
            return (a >= b) ? (a - b) : 0ull;
        }

        bool ResolveAdapterFromDevice(ID3D12Device* device, ComPtr<IDXGIAdapter>& outAdapter)
        {
            outAdapter.Reset();
            if (device == nullptr)
                return false;

            ComPtr<IDXGIFactory4> factory;
            if (FAILED(CreateDXGIFactory2(0, MY_IID_PPV_ARGS(&factory))))
                return false;

            const LUID luid = device->GetAdapterLuid();
            ComPtr<IDXGIAdapter1> adapter1;
            if (FAILED(factory->EnumAdapterByLuid(luid, MY_IID_PPV_ARGS(&adapter1))))
                return false;

            outAdapter = adapter1;
            return outAdapter != nullptr;
        }

        bool QueryNotZeroedSupported(ID3D12Device* device)
        {
            if (device == nullptr)
                return false;

            ComPtr<ID3D12Device8> device8;
            if (FAILED(device->QueryInterface(MY_IID_PPV_ARGS(&device8))))
                return false;

            D3D12_FEATURE_DATA_D3D12_OPTIONS7 options7 = {};
            return SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &options7, sizeof(options7)));
        }

        D3D12MA::Pool* SelectCustomPool(GpuMemoryPool pool, D3D12_RESOURCE_FLAGS resourceFlags)
        {
            if (pool == GpuMemoryPool::Default)
                return nullptr;

            if (pool == GpuMemoryPool::RenderTargets && !s_RenderTargetsAllowsNonRtDs)
            {
                const bool isRtOrDs = (resourceFlags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) != 0;
                if (!isRtOrDs)
                    return nullptr;
            }

            return GetPool(pool);
        }

        D3D12MA::Pool* SelectCustomPoolForHeapFlags(GpuMemoryPool pool, D3D12_HEAP_FLAGS heapFlags)
        {
            if (pool == GpuMemoryPool::Default)
                return nullptr;

            if (pool == GpuMemoryPool::RenderTargets && !s_RenderTargetsAllowsNonRtDs)
            {
                // On ResourceHeapTier 1, RenderTargets pool is ALLOW_ONLY_RT_DS_TEXTURES.
                // Only route allocations whose requested heap class matches RT/DS textures.
                constexpr D3D12_HEAP_FLAGS kResourceClassMask =
                    D3D12_HEAP_FLAG_DENY_BUFFERS |
                    D3D12_HEAP_FLAG_DENY_RT_DS_TEXTURES |
                    D3D12_HEAP_FLAG_DENY_NON_RT_DS_TEXTURES;
                const D3D12_HEAP_FLAGS requestedClass = heapFlags & kResourceClassMask;
                if (requestedClass != D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES)
                    return nullptr;
            }

            return GetPool(pool);
        }

        void ApplyResourceDebugName(ID3D12Resource* resource, const wchar_t* debugName)
        {
            if (debugName == nullptr || debugName[0] == L'\0')
                return;

#ifndef RELEASE
            if (resource != nullptr)
                resource->SetName(debugName);
#else
            (void)resource;
#endif
        }

        void ApplyDebugNames(D3D12MA::Allocation* allocation, ID3D12Resource* resource, const wchar_t* debugName)
        {
            if (debugName == nullptr || debugName[0] == L'\0')
                return;

            ASSERT(allocation != nullptr);
            allocation->SetName(debugName);
            ApplyResourceDebugName(resource, debugName);
        }

        HRESULT CreateNamedPool(GpuMemoryPool poolId, const D3D12MA::POOL_DESC& desc, const wchar_t* name)
        {
            ComPtr<D3D12MA::Pool> pool;
            const HRESULT hr = s_Allocator->CreatePool(&desc, pool.GetAddressOf());
            if (FAILED(hr))
            {
                Utility::Printf(L"GpuMemory: failed to create custom pool '%ls' (hr=0x%08X)\n", name, hr);
                return hr;
            }

            pool->SetName(name);
            s_Pools[PoolIndex(poolId)] = std::move(pool);
            return S_OK;
        }
    }

    void Initialize(ID3D12Device* device, IDXGIAdapter* adapter)
    {
        if (s_Allocator != nullptr)
            Shutdown();

        ASSERT(device != nullptr, "GpuMemory::Initialize requires a valid ID3D12Device.");
        if (device == nullptr)
            return;

        ComPtr<IDXGIAdapter> resolvedAdapter = adapter;
        if (resolvedAdapter == nullptr)
            ResolveAdapterFromDevice(device, resolvedAdapter);

        ASSERT(resolvedAdapter != nullptr, "GpuMemory::Initialize failed to resolve DXGI adapter from device LUID.");

        D3D12MA::ALLOCATOR_DESC allocatorDesc = {};
        allocatorDesc.Flags = static_cast<D3D12MA::ALLOCATOR_FLAGS>(
            D3D12MA::ALLOCATOR_FLAG_DEFAULT_POOLS_NOT_ZEROED |
            D3D12MA::ALLOCATOR_FLAG_MSAA_TEXTURES_ALWAYS_COMMITTED);
        allocatorDesc.pDevice = device;
        allocatorDesc.pAdapter = resolvedAdapter.Get();
        allocatorDesc.PreferredBlockSize = kDefaultBlockSizeBytes;

        ASSERT_SUCCEEDED(D3D12MA::CreateAllocator(&allocatorDesc, s_Allocator.GetAddressOf()));
        ASSERT(s_Allocator != nullptr);

        s_Device = device;

        const bool notZeroedSupported = QueryNotZeroedSupported(device);
        const D3D12_HEAP_FLAGS notZeroedFlag = notZeroedSupported
            ? D3D12_HEAP_FLAG_CREATE_NOT_ZEROED
            : D3D12_HEAP_FLAG_NONE;
        const D3D12_RESOURCE_HEAP_TIER heapTier = s_Allocator->GetD3D12Options().ResourceHeapTier;
        s_RenderTargetsAllowsNonRtDs = (heapTier >= D3D12_RESOURCE_HEAP_TIER_2);

        // RenderTargets pool: isolated from scene assets so window/DLSS resizes reclaim full blocks cleanly.
        // BlockSize = 0 keeps D3D12MA's 64 MiB preferred block size while allowing > 32 MiB RTs
        // (e.g. IBLCubeMap, 4K HDR targets, VSM page pool) and MSAA targets to use committed allocations
        // within the same HIGH-priority pool.
        {
            D3D12MA::POOL_DESC poolDesc = {};
            poolDesc.Flags = D3D12MA::POOL_FLAG_MSAA_TEXTURES_ALWAYS_COMMITTED;
            poolDesc.HeapProperties.Type = D3D12_HEAP_TYPE_DEFAULT;
            poolDesc.HeapFlags = (s_RenderTargetsAllowsNonRtDs
                ? D3D12_HEAP_FLAG_ALLOW_ALL_BUFFERS_AND_TEXTURES
                : D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES) | notZeroedFlag;
            poolDesc.BlockSize = 0;
            poolDesc.ResidencyPriority = D3D12_RESIDENCY_PRIORITY_HIGH;
            ASSERT_SUCCEEDED(CreateNamedPool(GpuMemoryPool::RenderTargets, poolDesc, L"RenderTargets"));
        }

        // VtResidentTails pool: packs sparse texture resident mip tails at 64 KiB tile alignment.
        // BlockSize = 0 enables D3D12MA's block size ramp (8 -> 16 -> 32 -> 64 MiB) for small/medium scenes
        // and preserves automatic committed fallback if an unusually large tail ever exceeds block capacity.
        {
            D3D12MA::POOL_DESC poolDesc = {};
            poolDesc.Flags = D3D12MA::POOL_FLAG_NONE;
            poolDesc.HeapProperties.Type = D3D12_HEAP_TYPE_DEFAULT;
            poolDesc.HeapFlags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES | notZeroedFlag;
            poolDesc.BlockSize = 0;
            poolDesc.MinAllocationAlignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
            poolDesc.ResidencyPriority = D3D12_RESIDENCY_PRIORITY_HIGH;
            ASSERT_SUCCEEDED(CreateNamedPool(GpuMemoryPool::VtResidentTails, poolDesc, L"VtResidentTails"));
        }

        // VtPhysicalTilePool: ALWAYS_COMMITTED gives each tile heap chunk a dedicated OS allocation for clean shrink on retire.
        {
            D3D12MA::POOL_DESC poolDesc = {};
            poolDesc.Flags = D3D12MA::POOL_FLAG_ALWAYS_COMMITTED;
            poolDesc.HeapProperties.Type = D3D12_HEAP_TYPE_DEFAULT;
            poolDesc.HeapFlags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES | notZeroedFlag;
            poolDesc.BlockSize = 0;
            poolDesc.ResidencyPriority = D3D12_RESIDENCY_PRIORITY_NORMAL;
            ASSERT_SUCCEEDED(CreateNamedPool(GpuMemoryPool::VtPhysicalTilePool, poolDesc, L"VtPhysicalTilePool"));
        }

        // VgGeometryChunks: ALWAYS_COMMITTED preserves exact 32 MiB OS shrink behavior for RelocateDrainingPages.
        {
            D3D12MA::POOL_DESC poolDesc = {};
            poolDesc.Flags = D3D12MA::POOL_FLAG_ALWAYS_COMMITTED;
            poolDesc.HeapProperties.Type = D3D12_HEAP_TYPE_DEFAULT;
            poolDesc.HeapFlags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS | notZeroedFlag;
            poolDesc.BlockSize = 0;
            poolDesc.ResidencyPriority = D3D12_RESIDENCY_PRIORITY_NORMAL;
            ASSERT_SUCCEEDED(CreateNamedPool(GpuMemoryPool::VgGeometryChunks, poolDesc, L"VgGeometryChunks"));
        }

        Utility::Printf(
            "D3D12MA initialized: ResourceHeapTier=%u, TightAlignment=%s, NotZeroed=%s, UMA=%s\n",
            static_cast<uint32_t>(heapTier),
            s_Allocator->IsTightAlignmentSupported() ? "true" : "false",
            notZeroedSupported ? "true" : "false",
            s_Allocator->IsUMA() ? "true" : "false");
    }

    void Shutdown()
    {
        if (s_Allocator != nullptr)
        {
            D3D12MA::Budget local = {};
            D3D12MA::Budget nonLocal = {};
            s_Allocator->GetBudget(&local, &nonLocal);
            ASSERT(
                local.Stats.AllocationCount == 0 && nonLocal.Stats.AllocationCount == 0,
                "GpuMemory::Shutdown called with %u local and %u non-local live D3D12MA allocations.",
                local.Stats.AllocationCount,
                nonLocal.Stats.AllocationCount);
        }

        // Release all custom pools before releasing the allocator.
        for (auto& pool : s_Pools)
            pool.Reset();

        s_Allocator.Reset();
        s_Device = nullptr;
        s_RenderTargetsAllowsNonRtDs = false;
    }

    bool IsInitialized()
    {
        return s_Allocator != nullptr;
    }

    D3D12MA::Allocator* GetAllocator()
    {
        return s_Allocator.Get();
    }

    D3D12MA::Pool* GetPool(GpuMemoryPool pool)
    {
        const size_t idx = PoolIndex(pool);
        if (idx >= kPoolCount)
            return nullptr;
        return s_Pools[idx].Get();
    }

    bool IsTightAlignmentSupported()
    {
        return s_Allocator != nullptr && s_Allocator->IsTightAlignmentSupported() != FALSE;
    }

    void SetCurrentFrameIndex(uint32_t frameIndex)
    {
        ASSERT(s_Allocator != nullptr, "GpuMemory::Initialize must be called before SetCurrentFrameIndex.");
        s_Allocator->SetCurrentFrameIndex(frameIndex);
    }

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
        const wchar_t* debugName)
    {
        ASSERT(s_Allocator != nullptr, "GpuMemory::Initialize must be called before CreateResource.");
        ASSERT(outAllocation != nullptr && outResource != nullptr, "GpuMemory::CreateResource requires non-null outputs.");
        ASSERT(pool == GpuMemoryPool::Default || heapType == D3D12_HEAP_TYPE_DEFAULT,
            "GpuMemory::CreateResource custom pools only support D3D12_HEAP_TYPE_DEFAULT.");
        ID3D12Device* targetDevice = (device != nullptr) ? device : Graphics::g_Device;
        ASSERT(targetDevice != nullptr && targetDevice == s_Device, "GpuMemory::CreateResource device mismatch.");

        if (outAllocation != nullptr)
            *outAllocation = nullptr;
        if (outResource != nullptr)
            *outResource = nullptr;

        if (s_Allocator == nullptr || outAllocation == nullptr || outResource == nullptr || targetDevice != s_Device)
            return E_UNEXPECTED;
        if (pool != GpuMemoryPool::Default && heapType != D3D12_HEAP_TYPE_DEFAULT)
            return E_INVALIDARG;

        D3D12MA::ALLOCATION_DESC allocDesc = {};
        allocDesc.Flags = allocFlags;
        allocDesc.HeapType = heapType;
        allocDesc.CustomPool = SelectCustomPool(pool, desc.Flags);

        const HRESULT hr = s_Allocator->CreateResource(
            &allocDesc,
            &desc,
            initialState,
            clearValue,
            outAllocation,
            MY_IID_PPV_ARGS(outResource));
        if (SUCCEEDED(hr))
            ApplyDebugNames(*outAllocation, *outResource, debugName);
        return hr;
    }

    HRESULT CreateBuffer(
        ID3D12Device* device,
        const D3D12_RESOURCE_DESC& desc,
        D3D12_RESOURCE_STATES initialState,
        D3D12_HEAP_TYPE heapType,
        GpuMemoryPool pool,
        D3D12MA::ALLOCATION_FLAGS allocFlags,
        D3D12MA::Allocation** outAllocation,
        ID3D12Resource** outResource,
        const wchar_t* debugName)
    {
        return CreateResource(
            device,
            desc,
            initialState,
            nullptr,
            heapType,
            pool,
            allocFlags,
            outAllocation,
            outResource,
            debugName);
    }

    HRESULT CreateTexture(
        ID3D12Device* device,
        const D3D12_RESOURCE_DESC& desc,
        D3D12_RESOURCE_STATES initialState,
        const D3D12_CLEAR_VALUE* clearValue,
        GpuMemoryPool pool,
        D3D12MA::ALLOCATION_FLAGS allocFlags,
        D3D12MA::Allocation** outAllocation,
        ID3D12Resource** outResource,
        const wchar_t* debugName)
    {
        return CreateResource(
            device,
            desc,
            initialState,
            clearValue,
            D3D12_HEAP_TYPE_DEFAULT,
            pool,
            allocFlags,
            outAllocation,
            outResource,
            debugName);
    }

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
        const wchar_t* debugName)
    {
        ASSERT(s_Allocator != nullptr, "GpuMemory::Initialize must be called before CreateResource2.");
        ASSERT(outAllocation != nullptr && outResource != nullptr, "GpuMemory::CreateResource2 requires non-null outputs.");
        ASSERT(pool == GpuMemoryPool::Default || heapType == D3D12_HEAP_TYPE_DEFAULT,
            "GpuMemory::CreateResource2 custom pools only support D3D12_HEAP_TYPE_DEFAULT.");
        ID3D12Device* targetDevice = (device != nullptr) ? device : Graphics::g_Device;
        ASSERT(targetDevice != nullptr && targetDevice == s_Device, "GpuMemory::CreateResource2 device mismatch.");

        if (outAllocation != nullptr)
            *outAllocation = nullptr;
        if (outResource != nullptr)
            *outResource = nullptr;

        if (s_Allocator == nullptr || outAllocation == nullptr || outResource == nullptr || targetDevice != s_Device)
            return E_UNEXPECTED;
        if (pool != GpuMemoryPool::Default && heapType != D3D12_HEAP_TYPE_DEFAULT)
            return E_INVALIDARG;

        D3D12MA::ALLOCATION_DESC allocDesc = {};
        allocDesc.Flags = allocFlags;
        allocDesc.HeapType = heapType;
        allocDesc.CustomPool = SelectCustomPool(pool, desc.Flags);

        const HRESULT hr = s_Allocator->CreateResource2(
            &allocDesc,
            &desc,
            initialState,
            clearValue,
            outAllocation,
            MY_IID_PPV_ARGS(outResource));
        if (SUCCEEDED(hr))
            ApplyDebugNames(*outAllocation, *outResource, debugName);
        return hr;
    }

    HRESULT AllocateMemory(
        ID3D12Device* device,
        const D3D12_RESOURCE_ALLOCATION_INFO& allocInfo,
        D3D12_HEAP_TYPE heapType,
        D3D12_HEAP_FLAGS heapFlags,
        GpuMemoryPool pool,
        D3D12MA::ALLOCATION_FLAGS allocFlags,
        D3D12MA::Allocation** outAllocation,
        const wchar_t* debugName)
    {
        ASSERT(s_Allocator != nullptr, "GpuMemory::Initialize must be called before AllocateMemory.");
        ASSERT(outAllocation != nullptr, "GpuMemory::AllocateMemory requires a non-null outAllocation.");
        ASSERT(pool == GpuMemoryPool::Default || heapType == D3D12_HEAP_TYPE_DEFAULT,
            "GpuMemory::AllocateMemory custom pools only support D3D12_HEAP_TYPE_DEFAULT.");
        ID3D12Device* targetDevice = (device != nullptr) ? device : Graphics::g_Device;
        ASSERT(targetDevice != nullptr && targetDevice == s_Device, "GpuMemory::AllocateMemory device mismatch.");

        if (outAllocation != nullptr)
            *outAllocation = nullptr;

        if (s_Allocator == nullptr || outAllocation == nullptr || targetDevice != s_Device)
            return E_UNEXPECTED;
        if (pool != GpuMemoryPool::Default && heapType != D3D12_HEAP_TYPE_DEFAULT)
            return E_INVALIDARG;

        D3D12MA::ALLOCATION_DESC allocDesc = {};
        allocDesc.Flags = allocFlags;
        allocDesc.HeapType = heapType;
        allocDesc.ExtraHeapFlags = heapFlags;
        allocDesc.CustomPool = SelectCustomPoolForHeapFlags(pool, heapFlags);

        const HRESULT hr = s_Allocator->AllocateMemory(&allocDesc, &allocInfo, outAllocation);
        if (SUCCEEDED(hr) && debugName != nullptr && debugName[0] != L'\0')
            (*outAllocation)->SetName(debugName);
        return hr;
    }

    HRESULT CreateAliasingResource(
        D3D12MA::Allocation* allocation,
        uint64_t allocationLocalOffset,
        const D3D12_RESOURCE_DESC& desc,
        D3D12_RESOURCE_STATES initialState,
        const D3D12_CLEAR_VALUE* clearValue,
        ID3D12Resource** outResource,
        const wchar_t* debugName)
    {
        ASSERT(s_Allocator != nullptr, "GpuMemory::Initialize must be called before CreateAliasingResource.");
        ASSERT(allocation != nullptr && outResource != nullptr, "GpuMemory::CreateAliasingResource requires non-null allocation and outResource.");

        if (outResource != nullptr)
            *outResource = nullptr;

        if (s_Allocator == nullptr || allocation == nullptr || outResource == nullptr)
            return E_UNEXPECTED;

        const HRESULT hr = s_Allocator->CreateAliasingResource(
            allocation,
            allocationLocalOffset,
            &desc,
            initialState,
            clearValue,
            MY_IID_PPV_ARGS(outResource));
        if (SUCCEEDED(hr))
            ApplyResourceDebugName(*outResource, debugName);
        return hr;
    }

    HRESULT CreateAliasingResource1(
        D3D12MA::Allocation* allocation,
        uint64_t allocationLocalOffset,
        const D3D12_RESOURCE_DESC1& desc,
        D3D12_RESOURCE_STATES initialState,
        const D3D12_CLEAR_VALUE* clearValue,
        ID3D12Resource** outResource,
        const wchar_t* debugName)
    {
        ASSERT(s_Allocator != nullptr, "GpuMemory::Initialize must be called before CreateAliasingResource1.");
        ASSERT(allocation != nullptr && outResource != nullptr, "GpuMemory::CreateAliasingResource1 requires non-null allocation and outResource.");

        if (outResource != nullptr)
            *outResource = nullptr;

        if (s_Allocator == nullptr || allocation == nullptr || outResource == nullptr)
            return E_UNEXPECTED;

        const HRESULT hr = s_Allocator->CreateAliasingResource1(
            allocation,
            allocationLocalOffset,
            &desc,
            initialState,
            clearValue,
            MY_IID_PPV_ARGS(outResource));
        if (SUCCEEDED(hr))
            ApplyResourceDebugName(*outResource, debugName);
        return hr;
    }

    bool GetPoolStats(GpuMemoryPool pool, PoolStats& outStats)
    {
        ASSERT(s_Allocator != nullptr, "GpuMemory::Initialize must be called before GetPoolStats.");
        outStats = {};
        if (s_Allocator == nullptr)
            return false;

        if (pool == GpuMemoryPool::Default)
        {
            MemorySnapshot snapshot = {};
            if (!GetMemorySnapshot(snapshot))
                return false;
            outStats = snapshot.StaticDefault;
            return true;
        }

        D3D12MA::Pool* customPool = GetPool(pool);
        if (customPool == nullptr)
            return false;

        D3D12MA::Statistics stats = {};
        customPool->GetStatistics(&stats);
        outStats = ConvertStats(stats);
        return true;
    }

    bool GetBudgetStats(BudgetStats& outStats)
    {
        ASSERT(s_Allocator != nullptr, "GpuMemory::Initialize must be called before GetBudgetStats.");
        outStats = {};
        if (s_Allocator == nullptr)
            return false;

        D3D12MA::Budget local = {};
        D3D12MA::Budget nonLocal = {};
        s_Allocator->GetBudget(&local, &nonLocal);

        outStats.LocalStats = ConvertStats(local.Stats);
        outStats.LocalUsageBytes = local.UsageBytes;
        outStats.LocalBudgetBytes = local.BudgetBytes;
        outStats.NonLocalStats = ConvertStats(nonLocal.Stats);
        outStats.NonLocalUsageBytes = nonLocal.UsageBytes;
        outStats.NonLocalBudgetBytes = nonLocal.BudgetBytes;
        return true;
    }

    bool GetMemorySnapshot(MemorySnapshot& outSnapshot)
    {
        ASSERT(s_Allocator != nullptr, "GpuMemory::Initialize must be called before GetMemorySnapshot.");
        outSnapshot = {};
        if (s_Allocator == nullptr)
            return false;

        if (!GetBudgetStats(outSnapshot.Budget))
            return false;

        auto readPool = [](GpuMemoryPool pool, PoolStats& dst)
        {
            D3D12MA::Pool* p = GetPool(pool);
            ASSERT(p != nullptr);
            if (p == nullptr)
                return;

            D3D12MA::Statistics stats = {};
            p->GetStatistics(&stats);
            dst = ConvertStats(stats);
        };

        readPool(GpuMemoryPool::RenderTargets, outSnapshot.RenderTargets);
        readPool(GpuMemoryPool::VtResidentTails, outSnapshot.VtResidentTails);
        readPool(GpuMemoryPool::VtPhysicalTilePool, outSnapshot.VtPhysicalTilePool);
        readPool(GpuMemoryPool::VgGeometryChunks, outSnapshot.VgGeometryChunks);

        const uint32_t customBlocks =
            outSnapshot.RenderTargets.BlockCount +
            outSnapshot.VtResidentTails.BlockCount +
            outSnapshot.VtPhysicalTilePool.BlockCount +
            outSnapshot.VgGeometryChunks.BlockCount;
        const uint32_t customAllocs =
            outSnapshot.RenderTargets.AllocationCount +
            outSnapshot.VtResidentTails.AllocationCount +
            outSnapshot.VtPhysicalTilePool.AllocationCount +
            outSnapshot.VgGeometryChunks.AllocationCount;
        const uint64_t customBlockBytes =
            outSnapshot.RenderTargets.BlockBytes +
            outSnapshot.VtResidentTails.BlockBytes +
            outSnapshot.VtPhysicalTilePool.BlockBytes +
            outSnapshot.VgGeometryChunks.BlockBytes;
        const uint64_t customAllocBytes =
            outSnapshot.RenderTargets.AllocationBytes +
            outSnapshot.VtResidentTails.AllocationBytes +
            outSnapshot.VtPhysicalTilePool.AllocationBytes +
            outSnapshot.VgGeometryChunks.AllocationBytes;

        outSnapshot.StaticDefault.BlockCount = SaturatingSub(outSnapshot.Budget.LocalStats.BlockCount, customBlocks);
        outSnapshot.StaticDefault.AllocationCount = SaturatingSub(outSnapshot.Budget.LocalStats.AllocationCount, customAllocs);
        outSnapshot.StaticDefault.BlockBytes = SaturatingSub(outSnapshot.Budget.LocalStats.BlockBytes, customBlockBytes);
        outSnapshot.StaticDefault.AllocationBytes = SaturatingSub(outSnapshot.Budget.LocalStats.AllocationBytes, customAllocBytes);

        outSnapshot.Staging = outSnapshot.Budget.NonLocalStats;
        return true;
    }

    std::wstring BuildStatsJson(bool detailedMap)
    {
        ASSERT(s_Allocator != nullptr, "GpuMemory::Initialize must be called before BuildStatsJson.");
        if (s_Allocator == nullptr)
            return {};

        WCHAR* rawStats = nullptr;
        s_Allocator->BuildStatsString(&rawStats, detailedMap ? TRUE : FALSE);
        if (rawStats == nullptr)
            return {};

        const WCHAR* start = (rawStats[0] == 0xFEFF) ? (rawStats + 1) : rawStats;
        std::wstring result(start);
        s_Allocator->FreeStatsString(rawStats);
        return result;
    }

    bool DumpStatsJson(const std::wstring& filePath, bool detailedMap)
    {
        ASSERT(s_Allocator != nullptr, "GpuMemory::Initialize must be called before DumpStatsJson.");
        if (s_Allocator == nullptr || filePath.empty())
            return false;

        const std::wstring jsonWide = BuildStatsJson(detailedMap);
        if (jsonWide.empty())
            return false;

        const int utf8Bytes = WideCharToMultiByte(
            CP_UTF8,
            0,
            jsonWide.data(),
            static_cast<int>(jsonWide.size()),
            nullptr,
            0,
            nullptr,
            nullptr);
        if (utf8Bytes <= 0)
            return false;

        std::string utf8(static_cast<size_t>(utf8Bytes), '\0');
        if (WideCharToMultiByte(
                CP_UTF8,
                0,
                jsonWide.data(),
                static_cast<int>(jsonWide.size()),
                utf8.data(),
                utf8Bytes,
                nullptr,
                nullptr) <= 0)
        {
            return false;
        }

        const std::filesystem::path outPath(filePath);
        if (!outPath.parent_path().empty())
        {
            std::error_code ec;
            std::filesystem::create_directories(outPath.parent_path(), ec);
        }

        std::ofstream out(outPath, std::ios::binary | std::ios::trunc);
        if (!out.is_open())
            return false;

        out.write(utf8.data(), static_cast<std::streamsize>(utf8.size()));
        return out.good();
    }
}
