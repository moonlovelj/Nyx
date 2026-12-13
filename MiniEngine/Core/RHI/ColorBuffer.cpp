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
#include "ColorBuffer.h"
#include "GraphicsCommon.h"
#include "CommandContext.h"
#include "EsramAllocator.h"

using namespace Graphics;

void ColorBuffer::CreateDerivedViews(ID3D12Device* Device, DXGI_FORMAT Format, uint32_t ArraySize, uint32_t NumMips, bool isCubeMap)
{
    //ASSERT(ArraySize == 1 || NumMips == 1, "We don't support auto-mips on texture arrays");

    m_NumMipMaps = NumMips - 1;
    m_IsCubeMap = isCubeMap;
    ASSERT(NumMips <= _countof(m_UAVHandle));

    D3D12_RENDER_TARGET_VIEW_DESC RTVDesc = {};
    D3D12_UNORDERED_ACCESS_VIEW_DESC UAVDesc = {};
    D3D12_SHADER_RESOURCE_VIEW_DESC SRVDesc = {};

    RTVDesc.Format = Format;
    UAVDesc.Format = GetUAVFormat(Format);
    SRVDesc.Format = Format;
    SRVDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;

    if (ArraySize > 1)
    {
        RTVDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
        RTVDesc.Texture2DArray.MipSlice = 0;
        RTVDesc.Texture2DArray.FirstArraySlice = 0;
        RTVDesc.Texture2DArray.ArraySize = (UINT)ArraySize;

        UAVDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
        UAVDesc.Texture2DArray.MipSlice = 0;
        UAVDesc.Texture2DArray.FirstArraySlice = 0;
        UAVDesc.Texture2DArray.ArraySize = (UINT)ArraySize;

        if (isCubeMap)
        {
            SRVDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
            SRVDesc.TextureCube.MipLevels = NumMips;
            SRVDesc.TextureCube.MostDetailedMip = 0;
            SRVDesc.TextureCube.ResourceMinLODClamp = 0.0f;
        }
        else
        {
            SRVDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            SRVDesc.Texture2DArray.MipLevels = NumMips;
            SRVDesc.Texture2DArray.MostDetailedMip = 0;
            SRVDesc.Texture2DArray.FirstArraySlice = 0;
            SRVDesc.Texture2DArray.ArraySize = (UINT)ArraySize;
            SRVDesc.Texture2DArray.PlaneSlice = 0;
            SRVDesc.Texture2DArray.ResourceMinLODClamp = 0.0f;
        }
    }
    else if (m_FragmentCount > 1)
    {
        RTVDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMS;
        SRVDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
    }
    else 
    {
        RTVDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        RTVDesc.Texture2D.MipSlice = 0;

        UAVDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        UAVDesc.Texture2D.MipSlice = 0;

        SRVDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        SRVDesc.Texture2D.MipLevels = NumMips;
        SRVDesc.Texture2D.MostDetailedMip = 0;
    }

    if (m_AllowRenderTarget && m_RTVHandle.ptr == D3D12_GPU_VIRTUAL_ADDRESS_UNKNOWN)
        m_RTVHandle = Graphics::AllocateDescriptor(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    if (m_SRVHandle.ptr == D3D12_GPU_VIRTUAL_ADDRESS_UNKNOWN)
    {
        m_SRVHandle = Graphics::AllocateDescriptor(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        if (isCubeMap)
        {
            m_ArraySRVHandle = Graphics::AllocateDescriptor(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
    }

    ID3D12Resource* Resource = m_pResource.Get();

    // Create the render target view only for render-target-capable buffers.
    if (m_AllowRenderTarget)
        Device->CreateRenderTargetView(Resource, &RTVDesc, m_RTVHandle);

    // Create the shader resource view
    Device->CreateShaderResourceView(Resource, &SRVDesc, m_SRVHandle);

    if (isCubeMap)
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC ArraySRVDesc = {};
        ArraySRVDesc.Format = Format;
        ArraySRVDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        ArraySRVDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        ArraySRVDesc.Texture2DArray.MipLevels = NumMips;
        ArraySRVDesc.Texture2DArray.MostDetailedMip = 0;
        ArraySRVDesc.Texture2DArray.FirstArraySlice = 0;
        ArraySRVDesc.Texture2DArray.ArraySize = (UINT)ArraySize;
        ArraySRVDesc.Texture2DArray.PlaneSlice = 0;
        ArraySRVDesc.Texture2DArray.ResourceMinLODClamp = 0.0f;
        Device->CreateShaderResourceView(Resource, &ArraySRVDesc, m_ArraySRVHandle);
    }

    if (m_FragmentCount > 1)
        return;

    // Create per-mip UAVs and non-overlapping per-mip SRVs for valid DX12 mip generation.
    for (uint32_t i = 0; i < NumMips; ++i)
    {
        if (m_UAVHandle[i].ptr == D3D12_GPU_VIRTUAL_ADDRESS_UNKNOWN)
            m_UAVHandle[i] = Graphics::AllocateDescriptor(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        if (m_MipSRVHandle[i].ptr == D3D12_GPU_VIRTUAL_ADDRESS_UNKNOWN)
            m_MipSRVHandle[i] = Graphics::AllocateDescriptor(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        if (ArraySize > 1)
            UAVDesc.Texture2DArray.MipSlice = i;
        else
            UAVDesc.Texture2D.MipSlice = i;
        Device->CreateUnorderedAccessView(Resource, nullptr, &UAVDesc, m_UAVHandle[i]);

        D3D12_SHADER_RESOURCE_VIEW_DESC MipSRVDesc = {};
        MipSRVDesc.Format = Format;
        MipSRVDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        if (isCubeMap)
        {
            MipSRVDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
            MipSRVDesc.TextureCube.MostDetailedMip = i;
            MipSRVDesc.TextureCube.MipLevels = 1;
            MipSRVDesc.TextureCube.ResourceMinLODClamp = 0.0f;
        }
        else if (ArraySize > 1)
        {
            MipSRVDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            MipSRVDesc.Texture2DArray.MostDetailedMip = i;
            MipSRVDesc.Texture2DArray.MipLevels = 1;
            MipSRVDesc.Texture2DArray.FirstArraySlice = 0;
            MipSRVDesc.Texture2DArray.ArraySize = (UINT)ArraySize;
            MipSRVDesc.Texture2DArray.PlaneSlice = 0;
            MipSRVDesc.Texture2DArray.ResourceMinLODClamp = 0.0f;
        }
        else
        {
            MipSRVDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            MipSRVDesc.Texture2D.MostDetailedMip = i;
            MipSRVDesc.Texture2D.MipLevels = 1;
            MipSRVDesc.Texture2D.PlaneSlice = 0;
            MipSRVDesc.Texture2D.ResourceMinLODClamp = 0.0f;
        }
        Device->CreateShaderResourceView(Resource, &MipSRVDesc, m_MipSRVHandle[i]);
    }
}

void ColorBuffer::CreateFromSwapChain( const std::wstring& Name, ID3D12Resource* BaseResource )
{
    AssociateWithResource(Graphics::g_Device, Name, BaseResource, D3D12_RESOURCE_STATE_PRESENT);

    //m_UAVHandle[0] = Graphics::AllocateDescriptor(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    //Graphics::g_Device->CreateUnorderedAccessView(m_pResource.Get(), nullptr, nullptr, m_UAVHandle[0]);

    m_RTVHandle = Graphics::AllocateDescriptor(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    Graphics::g_Device->CreateRenderTargetView(m_pResource.Get(), nullptr, m_RTVHandle);
}

void ColorBuffer::Create(const std::wstring& Name, uint32_t Width, uint32_t Height, uint32_t NumMips,
    DXGI_FORMAT Format, D3D12_GPU_VIRTUAL_ADDRESS VidMem)
{
    NumMips = (NumMips == 0 ? ComputeNumMips(Width, Height) : NumMips);
    D3D12_RESOURCE_FLAGS Flags = CombineResourceFlags();
    D3D12_RESOURCE_DESC ResourceDesc = DescribeTex2D(Width, Height, 1, NumMips, Format, Flags);

    ResourceDesc.SampleDesc.Count = m_FragmentCount;
    ResourceDesc.SampleDesc.Quality = 0;

    D3D12_CLEAR_VALUE ClearValue = {};
    ClearValue.Format = Format;
    ClearValue.Color[0] = m_ClearColor.R();
    ClearValue.Color[1] = m_ClearColor.G();
    ClearValue.Color[2] = m_ClearColor.B();
    ClearValue.Color[3] = m_ClearColor.A();

    CreateTextureResource(Graphics::g_Device, Name, ResourceDesc, ClearValue, VidMem);
    CreateDerivedViews(Graphics::g_Device, Format, 1, NumMips);
}

void ColorBuffer::Create(const std::wstring& Name, uint32_t Width, uint32_t Height, uint32_t NumMips,
    DXGI_FORMAT Format, EsramAllocator&)
{
    Create(Name, Width, Height, NumMips, Format);
}

void ColorBuffer::CreateArray( const std::wstring& Name, uint32_t Width, uint32_t Height, uint32_t ArrayCount,
    DXGI_FORMAT Format, D3D12_GPU_VIRTUAL_ADDRESS VidMem )
{
    D3D12_RESOURCE_FLAGS Flags = CombineResourceFlags();
    D3D12_RESOURCE_DESC ResourceDesc = DescribeTex2D(Width, Height, ArrayCount, 1, Format, Flags);

    D3D12_CLEAR_VALUE ClearValue = {};
    ClearValue.Format = Format;
    ClearValue.Color[0] = m_ClearColor.R();
    ClearValue.Color[1] = m_ClearColor.G();
    ClearValue.Color[2] = m_ClearColor.B();
    ClearValue.Color[3] = m_ClearColor.A();

    CreateTextureResource(Graphics::g_Device, Name, ResourceDesc, ClearValue, VidMem);
    CreateDerivedViews(Graphics::g_Device, Format, ArrayCount, 1);
}

void ColorBuffer::CreateArray( const std::wstring& Name, uint32_t Width, uint32_t Height, uint32_t ArrayCount,
    DXGI_FORMAT Format, EsramAllocator& )
{
    CreateArray(Name, Width, Height, ArrayCount, Format);
}

void ColorBuffer::CreateCube(const std::wstring& Name, uint32_t Width, uint32_t Height, uint32_t NumMips,
    DXGI_FORMAT Format, D3D12_GPU_VIRTUAL_ADDRESS VidMemPtr)
{
    NumMips = (NumMips == 0 ? ComputeNumMips(Width, Height) : NumMips);
    D3D12_RESOURCE_FLAGS Flags = CombineResourceFlags();
    D3D12_RESOURCE_DESC ResourceDesc = DescribeTex2D(Width, Height, 6, NumMips, Format, Flags);

    D3D12_CLEAR_VALUE ClearValue = {};
    ClearValue.Format = Format;
    ClearValue.Color[0] = m_ClearColor.R();
    ClearValue.Color[1] = m_ClearColor.G();
    ClearValue.Color[2] = m_ClearColor.B();
    ClearValue.Color[3] = m_ClearColor.A();

    CreateTextureResource(Graphics::g_Device, Name, ResourceDesc, ClearValue, VidMemPtr);
    CreateDerivedViews(Graphics::g_Device, Format, 6, NumMips, true);
}

void ColorBuffer::CreateCube(const std::wstring& Name, uint32_t Width, uint32_t Height, uint32_t NumMips,
    DXGI_FORMAT Format, EsramAllocator&)
{
    CreateCube(Name, Width, Height, NumMips, Format);
}


void ColorBuffer::GenerateMipMaps(CommandContext& BaseContext)
{
    if (m_NumMipMaps == 0)
        return;

    ComputeContext& Context = BaseContext.GetComputeContext();

    Context.SetRootSignature(Graphics::g_CommonRS);

    const D3D12_RESOURCE_DESC& Desc = GetResource()->GetDesc();
    const uint32_t ArraySize = Desc.DepthOrArraySize;
    const uint32_t TotalMips = m_NumMipMaps + 1;

    // Establish uniform UAV state across all subresources, then transition Mip 0 to
    // NON_PIXEL_SHADER_RESOURCE so every pass reads strictly from SRV subresources and
    // writes strictly to distinct UAV subresources (zero DX12 state overlap).
    Context.TransitionResource(*this, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true);

    auto TransitionMipRangeToSRV = [&](uint32_t FirstMip, uint32_t MipCount)
    {
        for (uint32_t Mip = FirstMip; Mip < FirstMip + MipCount; ++Mip)
        {
            for (uint32_t Slice = 0; Slice < ArraySize; ++Slice)
            {
                const uint32_t Subresource = D3D12CalcSubresource(Mip, Slice, 0, TotalMips, ArraySize);
                Context.TransitionSubresource(*this, Subresource,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
        }
        Context.FlushResourceBarriers();
    };

    TransitionMipRangeToSRV(0, 1);

    if (m_IsCubeMap && ArraySize == 6)
    {
        Context.SetPipelineState(Graphics::g_GenerateMipsCubeLinearPSO);

        for (uint32_t DstMip = 1; DstMip < TotalMips; ++DstMip)
        {
            const uint32_t SrcMip = DstMip - 1;
            const uint32_t SrcSize = std::max(1u, m_Width >> SrcMip);
            const uint32_t DstSize = std::max(1u, m_Width >> DstMip);

            Context.SetConstants(0, DstSize, SrcSize);
            Context.SetDynamicDescriptor(1, 0, m_MipSRVHandle[SrcMip]);
            Context.SetDynamicDescriptor(2, 0, m_UAVHandle[DstMip]);

            const uint32_t GroupCountX = Math::DivideByMultiple(DstSize, 8);
            const uint32_t GroupCountY = Math::DivideByMultiple(DstSize, 8);
            Context.Dispatch(GroupCountX, GroupCountY, 6);

            TransitionMipRangeToSRV(DstMip, 1);
        }
    }
    else
    {
        for (uint32_t TopMip = 0; TopMip < m_NumMipMaps; )
        {
            uint32_t SrcWidth = m_Width >> TopMip;
            uint32_t SrcHeight = m_Height >> TopMip;
            uint32_t DstWidth = SrcWidth >> 1;
            uint32_t DstHeight = SrcHeight >> 1;

            // Determine if the first downsample is more than 2:1.  This happens whenever
            // the source width or height is odd.
            uint32_t NonPowerOfTwo = (SrcWidth & 1) | (SrcHeight & 1) << 1;

            // We can downsample up to four times, but if the ratio between levels is not
            // exactly 2:1, we have to shift our blend weights, which gets complicated or
            // expensive.  We use _BitScanForward to count number of zeros in the low bits.
            uint32_t AdditionalMips;
            _BitScanForward((unsigned long*)&AdditionalMips,
                (DstWidth == 1 ? DstHeight : DstWidth) | (DstHeight == 1 ? DstWidth : DstHeight));
            uint32_t NumMips = 1 + (AdditionalMips > 3 ? 3 : AdditionalMips);
            if (TopMip + NumMips > m_NumMipMaps)
                NumMips = m_NumMipMaps - TopMip;

            if (DstWidth == 0)
                DstWidth = 1;
            if (DstHeight == 0)
                DstHeight = 1;

            // Per-mip SRV has MostDetailedMip = TopMip, so SrcMipLevel is always 0.
            Context.SetDynamicDescriptor(1, 0, m_MipSRVHandle[TopMip]);
            Context.SetConstants(0, 0u, NumMips, 1.0f / DstWidth, 1.0f / DstHeight);
            Context.SetDynamicDescriptors(2, 0, NumMips, m_UAVHandle + TopMip + 1);

            if (ArraySize > 1)
            {
                if (m_Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)
                    Context.SetPipelineState(Graphics::g_GenerateMipsArrayGammaPSO[NonPowerOfTwo]);
                else
                    Context.SetPipelineState(Graphics::g_GenerateMipsArrayLinearPSO[NonPowerOfTwo]);

                __declspec(align(16)) struct ArrayConstants
                {
                    uint32_t SliceIndex;
                };

                for (uint32_t SliceIndex = 0; SliceIndex < ArraySize; ++SliceIndex)
                {
                    ArrayConstants cbData;
                    cbData.SliceIndex = SliceIndex;
                    Context.SetDynamicConstantBufferView(3, sizeof(ArrayConstants), &cbData);
                    Context.Dispatch2D(DstWidth, DstHeight);
                }
            }
            else
            {
                if (m_Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)
                    Context.SetPipelineState(Graphics::g_GenerateMipsGammaPSO[NonPowerOfTwo]);
                else
                    Context.SetPipelineState(Graphics::g_GenerateMipsLinearPSO[NonPowerOfTwo]);

                Context.Dispatch2D(DstWidth, DstHeight);
            }

            TransitionMipRangeToSRV(TopMip + 1, NumMips);

            TopMip += NumMips;
        }
    }

    // All subresources are now uniformly in NON_PIXEL_SHADER_RESOURCE.
    Context.SetTrackedResourceState(*this, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Context.TransitionResource(*this, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
}
