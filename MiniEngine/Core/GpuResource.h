//
// Copyright (c) Microsoft. All rights reserved.
// This code is licensed under the MIT License (MIT).
// THIS CODE IS PROVIDED *AS IS* WITHOUT WARRANTY OF
// ANY KIND, EITHER EXPRESS OR IMPLIED, INCLUDING ANY
// IMPLIED WARRANTIES OF FITNESS FOR A PARTICULAR
// PURPOSE, MERCHANTABILITY, OR NON-INFRINGEMENT.
//
// Developed by Minigraph
//
// Author:  James Stanard 
//

#pragma once

#include <wrl/client.h>

#pragma warning(push)
#pragma warning(disable: 4100 4127 4189 4324)
#include <D3D12MemAlloc.h>
#pragma warning(pop)

// Owns an (ID3D12Resource, D3D12MA::Allocation) pair and guarantees safe release order
// (ID3D12Resource is always released before its backing D3D12MA::Allocation).
struct GpuAllocatedResource
{
    GpuAllocatedResource() = default;
    GpuAllocatedResource(const GpuAllocatedResource&) = default;

    GpuAllocatedResource(GpuAllocatedResource&& rhs) noexcept
        : Allocation(std::move(rhs.Allocation))
        , Resource(std::move(rhs.Resource))
    {
    }

    GpuAllocatedResource& operator=(const GpuAllocatedResource& rhs)
    {
        if (this != &rhs)
        {
            Microsoft::WRL::ComPtr<D3D12MA::Allocation> oldAllocation = std::move(Allocation);
            Resource = rhs.Resource;
            Allocation = rhs.Allocation;
        }
        return *this;
    }

    GpuAllocatedResource& operator=(GpuAllocatedResource&& rhs) noexcept
    {
        if (this != &rhs)
        {
            Microsoft::WRL::ComPtr<D3D12MA::Allocation> oldAllocation = std::move(Allocation);
            Resource = std::move(rhs.Resource);
            Allocation = std::move(rhs.Allocation);
        }
        return *this;
    }

    ~GpuAllocatedResource() { Reset(); }

    void Reset()
    {
        Resource.Reset();
        Allocation.Reset();
    }

    bool IsValid() const { return Resource != nullptr; }

    Microsoft::WRL::ComPtr<D3D12MA::Allocation> Allocation;
    Microsoft::WRL::ComPtr<ID3D12Resource> Resource;
};

class GpuResource
{
    friend class CommandContext;
    friend class GraphicsContext;
    friend class ComputeContext;

public:
    GpuResource() :
        m_UsageState(D3D12_RESOURCE_STATE_COMMON),
        m_TransitioningState((D3D12_RESOURCE_STATES)-1),
        m_GpuVirtualAddress(D3D12_GPU_VIRTUAL_ADDRESS_NULL)
    {
    }

    GpuResource(ID3D12Resource* pResource, D3D12_RESOURCE_STATES CurrentState) :
        m_pResource(pResource),
        m_UsageState(CurrentState),
        m_TransitioningState((D3D12_RESOURCE_STATES)-1),
        m_GpuVirtualAddress(D3D12_GPU_VIRTUAL_ADDRESS_NULL)
    {
    }

    GpuResource(ID3D12Resource* pResource, D3D12MA::Allocation* pAllocation, D3D12_RESOURCE_STATES CurrentState) :
        m_pAllocation(pAllocation),
        m_pResource(pResource),
        m_UsageState(CurrentState),
        m_TransitioningState((D3D12_RESOURCE_STATES)-1),
        m_GpuVirtualAddress(D3D12_GPU_VIRTUAL_ADDRESS_NULL)
    {
    }

    GpuResource(const GpuResource& rhs) = default;

    GpuResource(GpuResource&& rhs) noexcept :
        m_pAllocation(std::move(rhs.m_pAllocation)),
        m_pResource(std::move(rhs.m_pResource)),
        m_UsageState(rhs.m_UsageState),
        m_TransitioningState(rhs.m_TransitioningState),
        m_InitialDiscardState(rhs.m_InitialDiscardState),
        m_NeedsInitialDiscard(rhs.m_NeedsInitialDiscard),
        m_GpuVirtualAddress(rhs.m_GpuVirtualAddress),
        m_VersionID(rhs.m_VersionID)
    {
        rhs.m_GpuVirtualAddress = D3D12_GPU_VIRTUAL_ADDRESS_NULL;
        rhs.m_UsageState = D3D12_RESOURCE_STATE_COMMON;
        rhs.m_TransitioningState = (D3D12_RESOURCE_STATES)-1;
        rhs.m_InitialDiscardState = D3D12_RESOURCE_STATE_COMMON;
        rhs.m_NeedsInitialDiscard = false;
    }

    GpuResource& operator=(const GpuResource& rhs)
    {
        if (this != &rhs)
        {
            Microsoft::WRL::ComPtr<D3D12MA::Allocation> oldAllocation = std::move(m_pAllocation);
            m_pResource = rhs.m_pResource;
            m_pAllocation = rhs.m_pAllocation;
            m_UsageState = rhs.m_UsageState;
            m_TransitioningState = rhs.m_TransitioningState;
            m_InitialDiscardState = rhs.m_InitialDiscardState;
            m_NeedsInitialDiscard = rhs.m_NeedsInitialDiscard;
            m_GpuVirtualAddress = rhs.m_GpuVirtualAddress;
            ++m_VersionID;
        }
        return *this;
    }

    GpuResource& operator=(GpuResource&& rhs) noexcept
    {
        if (this != &rhs)
        {
            Microsoft::WRL::ComPtr<D3D12MA::Allocation> oldAllocation = std::move(m_pAllocation);
            m_pResource = std::move(rhs.m_pResource);
            m_pAllocation = std::move(rhs.m_pAllocation);
            m_UsageState = rhs.m_UsageState;
            m_TransitioningState = rhs.m_TransitioningState;
            m_InitialDiscardState = rhs.m_InitialDiscardState;
            m_NeedsInitialDiscard = rhs.m_NeedsInitialDiscard;
            m_GpuVirtualAddress = rhs.m_GpuVirtualAddress;
            rhs.m_GpuVirtualAddress = D3D12_GPU_VIRTUAL_ADDRESS_NULL;
            rhs.m_UsageState = D3D12_RESOURCE_STATE_COMMON;
            rhs.m_TransitioningState = (D3D12_RESOURCE_STATES)-1;
            rhs.m_InitialDiscardState = D3D12_RESOURCE_STATE_COMMON;
            rhs.m_NeedsInitialDiscard = false;
            ++m_VersionID;
        }
        return *this;
    }

    ~GpuResource() { Destroy(); }

    virtual void Destroy()
    {
        m_pResource.Reset();
        m_pAllocation.Reset();
        m_UsageState = D3D12_RESOURCE_STATE_COMMON;
        m_TransitioningState = (D3D12_RESOURCE_STATES)-1;
        m_InitialDiscardState = D3D12_RESOURCE_STATE_COMMON;
        m_NeedsInitialDiscard = false;
        m_GpuVirtualAddress = D3D12_GPU_VIRTUAL_ADDRESS_NULL;
        ++m_VersionID;
    }

    // Takes ownership of raw COM pointers without AddRef (matching ComPtr::Attach).
    void Attach(ID3D12Resource* pResource, D3D12MA::Allocation* pAllocation, D3D12_RESOURCE_STATES CurrentState)
    {
        Destroy();
        m_pResource.Attach(pResource);
        m_pAllocation.Attach(pAllocation);
        m_UsageState = CurrentState;
        m_TransitioningState = (D3D12_RESOURCE_STATES)-1;
        m_InitialDiscardState = D3D12_RESOURCE_STATE_COMMON;
        m_NeedsInitialDiscard = false;
        m_GpuVirtualAddress = D3D12_GPU_VIRTUAL_ADDRESS_NULL;
    }

    // Transfers ownership of both the D3D12 resource and its backing D3D12MA allocation
    // into an RAII GpuAllocatedResource for fence-deferred release.
    void DetachForDeferredRelease(GpuAllocatedResource& outDeferred)
    {
        outDeferred.Reset();
        outDeferred.Resource = std::move(m_pResource);
        outDeferred.Allocation = std::move(m_pAllocation);
        m_UsageState = D3D12_RESOURCE_STATE_COMMON;
        m_TransitioningState = (D3D12_RESOURCE_STATES)-1;
        m_InitialDiscardState = D3D12_RESOURCE_STATE_COMMON;
        m_NeedsInitialDiscard = false;
        m_GpuVirtualAddress = D3D12_GPU_VIRTUAL_ADDRESS_NULL;
        ++m_VersionID;
    }

    ID3D12Resource* operator->() { return m_pResource.Get(); }
    const ID3D12Resource* operator->() const { return m_pResource.Get(); }

    ID3D12Resource* GetResource() { return m_pResource.Get(); }
    const ID3D12Resource* GetResource() const { return m_pResource.Get(); }

    D3D12MA::Allocation* GetAllocation() { return m_pAllocation.Get(); }
    const D3D12MA::Allocation* GetAllocation() const { return m_pAllocation.Get(); }

    D3D12_RESOURCE_STATES GetUsageState() const { return m_UsageState; }
    void SetUsageState(D3D12_RESOURCE_STATES State)
    {
        m_UsageState = State;
        m_TransitioningState = (D3D12_RESOURCE_STATES)-1;
        m_InitialDiscardState = D3D12_RESOURCE_STATE_COMMON;
        m_NeedsInitialDiscard = false;
    }

    D3D12_GPU_VIRTUAL_ADDRESS GetGpuVirtualAddress() const { return m_GpuVirtualAddress; }

    uint32_t GetVersionID() const { return m_VersionID; }

protected:

    // Declared before m_pResource so member destruction order releases ID3D12Resource before D3D12MA::Allocation.
    Microsoft::WRL::ComPtr<D3D12MA::Allocation> m_pAllocation;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_pResource;
    D3D12_RESOURCE_STATES m_UsageState;
    D3D12_RESOURCE_STATES m_TransitioningState;
    D3D12_RESOURCE_STATES m_InitialDiscardState = D3D12_RESOURCE_STATE_COMMON;
    bool m_NeedsInitialDiscard = false;
    D3D12_GPU_VIRTUAL_ADDRESS m_GpuVirtualAddress;

    // Used to identify when a resource changes so descriptors can be copied etc.
    uint32_t m_VersionID = 0;
};
