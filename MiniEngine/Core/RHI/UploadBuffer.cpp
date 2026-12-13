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

#include "pch.h"
#include "UploadBuffer.h"
#include "GpuMemory.h"
#include "GraphicsCore.h"

using namespace Graphics;

void UploadBuffer::Create( const std::wstring& name, size_t BufferSize )
{
    Destroy();

    m_BufferSize = BufferSize;
    m_UsageState = D3D12_RESOURCE_STATE_GENERIC_READ;

    // Upload buffers must be 1-dimensional
    D3D12_RESOURCE_DESC ResourceDesc = {};
    ResourceDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    ResourceDesc.Width = m_BufferSize;
    ResourceDesc.Height = 1;
    ResourceDesc.DepthOrArraySize = 1;
    ResourceDesc.MipLevels = 1;
    ResourceDesc.Format = DXGI_FORMAT_UNKNOWN;
    ResourceDesc.SampleDesc.Count = 1;
    ResourceDesc.SampleDesc.Quality = 0;
    ResourceDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ResourceDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

    ASSERT_SUCCEEDED(GpuMemory::CreateBuffer(
        g_Device,
        ResourceDesc,
        D3D12_RESOURCE_STATE_GENERIC_READ,
        D3D12_HEAP_TYPE_UPLOAD,
        GpuMemoryPool::Default,
        D3D12MA::ALLOCATION_FLAG_NONE,
        m_pAllocation.GetAddressOf(),
        m_pResource.GetAddressOf(),
        name.c_str()));

    m_GpuVirtualAddress = m_pResource->GetGPUVirtualAddress();
}


void* UploadBuffer::Map(void)
{
    void* Memory;
    CD3DX12_RANGE BufferRange(0, m_BufferSize);
    m_pResource->Map(0, &BufferRange, &Memory);
    return Memory;
}

void UploadBuffer::Unmap(size_t begin, size_t end)
{
    CD3DX12_RANGE BufferRange(begin, std::min(end, m_BufferSize));
    m_pResource->Unmap(0, &BufferRange);
}
