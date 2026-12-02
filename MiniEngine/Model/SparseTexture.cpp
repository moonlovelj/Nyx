#include "SparseTexture.h"

#include "../Core/CommandContext.h"
#include "../Core/GraphicsCore.h"
#include "../Core/Math/Common.h"
#include "../Core/NyxVtLoader.h"

#include <algorithm>
#include <bit>
#include <cstring>

namespace TextureStreaming
{
    namespace
    {
        void SetError(std::string* outError, const std::string& message)
        {
            if (outError != nullptr)
                *outError = message;
        }

        bool IsValidD3D12AddressMode(D3D12_TEXTURE_ADDRESS_MODE mode)
        {
            return mode >= D3D12_TEXTURE_ADDRESS_MODE_WRAP && mode <= D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE;
        }

        bool ValidateStreamableTileCoord(
            const SparseTexture& texture,
            uint32_t mip,
            uint32_t tileX,
            uint32_t tileY,
            std::string* outError)
        {
            if (!texture.IsValid() || !texture.IsSparse())
            {
                SetError(outError, "Texture is not a valid sparse virtual texture");
                return false;
            }
            const TextureTilingLayout& tiling = texture.GetTilingLayout();
            if (mip >= tiling.GetFirstResidentMip() || mip >= tiling.SubresourceTilings.size())
            {
                SetError(outError, "Tile mip index is out of streamable range (resident tail cannot be modified)");
                return false;
            }
            const D3D12_SUBRESOURCE_TILING& sub = tiling.SubresourceTilings[mip];
            if (tileX >= sub.WidthInTiles || tileY >= sub.HeightInTiles)
            {
                SetError(outError, "Tile coordinate exceeds actual GetResourceTiling grid for mip");
                return false;
            }
            return true;
        }

        bool UploadTilePayloadForMip(
            CommandContext& ctx,
            ID3D12Resource* dstResource,
            DXGI_FORMAT gpuFormat,
            const Graphics::NyxVtTextureDesc& sourceDesc,
            uint32_t mip,
            uint32_t originX,
            uint32_t originY,
            uint32_t tileWidthTexels,
            uint32_t tileHeightTexels,
            const uint8_t* tileData,
            size_t tileDataSize,
            std::string* outError)
        {
            const uint32_t mipW = Graphics::ComputeNyxVtMipExtent(sourceDesc.Width, mip);
            const uint32_t mipH = Graphics::ComputeNyxVtMipExtent(sourceDesc.Height, mip);
            if (originX >= mipW || originY >= mipH)
            {
                SetError(outError, "Tile origin lies outside mip extents");
                return false;
            }

            const uint32_t blocksW = Graphics::ComputeNyxVtBlockCount(std::min(tileWidthTexels, mipW - originX), sourceDesc.BlockWidthTexels);
            const uint32_t blocksH = Graphics::ComputeNyxVtBlockCount(std::min(tileHeightTexels, mipH - originY), sourceDesc.BlockHeightTexels);
            const uint32_t srcRowPitch = blocksW * sourceDesc.BytesPerBlock;
            if (tileData == nullptr || tileDataSize < static_cast<size_t>(srcRowPitch) * blocksH)
            {
                SetError(outError, "Tile buffer is null or smaller than required BC block payload");
                return false;
            }

            Detail::StageAndCopyTextureRegion(
                ctx, dstResource, static_cast<UINT>(mip), originX, originY, gpuFormat,
                blocksW * sourceDesc.BlockWidthTexels, blocksH * sourceDesc.BlockHeightTexels,
                tileData, srcRowPitch, blocksH);
            return true;
        }
    } // namespace

    namespace Detail
    {
        HRESULT CreateDefaultTextureTileHeap(
            ID3D12Device* device,
            uint32_t tileCount,
            Microsoft::WRL::ComPtr<ID3D12Heap>& outHeap)
        {
            D3D12_HEAP_DESC desc = {};
            desc.SizeInBytes = static_cast<UINT64>(tileCount) * D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES;
            desc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
            desc.Properties.CreationNodeMask = 1;
            desc.Properties.VisibleNodeMask = 1;
            desc.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
            desc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
            return device->CreateHeap(&desc, MY_IID_PPV_ARGS(&outHeap));
        }

        bool BuildMipTileOffsets(
            const TextureTilingLayout& tiling,
            std::vector<uint32_t>& outMipTileOffsets,
            uint32_t& outTotalStreamableTiles)
        {
            outMipTileOffsets.clear();
            outTotalStreamableTiles = 0u;
            if (!tiling.IsStreamable())
                return false;

            const uint32_t streamableMips = tiling.GetStreamableMipCount();
            outMipTileOffsets.resize(streamableMips, 0u);
            for (uint32_t mip = 0u; mip < streamableMips; ++mip)
            {
                const D3D12_SUBRESOURCE_TILING& sub = tiling.SubresourceTilings[mip];
                if (sub.WidthInTiles == 0u || sub.HeightInTiles == 0u)
                    return false;
                outMipTileOffsets[mip] = outTotalStreamableTiles;
                outTotalStreamableTiles += static_cast<uint32_t>(sub.WidthInTiles) * sub.HeightInTiles;
            }
            return outTotalStreamableTiles > 0u;
        }

        // Stages row-major pixel/block data into upload memory and issues CopyTextureRegion.
        void StageAndCopyTextureRegion(
            CommandContext& ctx,
            ID3D12Resource* dstTexture,
            UINT dstSubresource,
            UINT dstX,
            UINT dstY,
            DXGI_FORMAT format,
            UINT boxWidthTexels,
            UINT boxHeightTexels,
            const uint8_t* srcData,
            UINT srcRowPitchBytes,
            UINT rowCount)
        {
            if (dstTexture == nullptr || srcData == nullptr || boxWidthTexels == 0u || boxHeightTexels == 0u || rowCount == 0u)
                return;

            const UINT dstRowPitch = static_cast<UINT>(
                Math::AlignUp(static_cast<size_t>(srcRowPitchBytes), D3D12_TEXTURE_DATA_PITCH_ALIGNMENT));
            const size_t copyBytes = static_cast<size_t>(dstRowPitch) * rowCount;

            DynAlloc alloc = ctx.ReserveUploadMemory(copyBytes + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
            const size_t alignedOffset = Math::AlignUp(alloc.Offset, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
            uint8_t* dstBase = static_cast<uint8_t*>(alloc.DataPtr) + (alignedOffset - alloc.Offset);

            for (UINT row = 0u; row < rowCount; ++row)
            {
                std::memcpy(
                    dstBase + static_cast<size_t>(row) * dstRowPitch,
                    srcData + static_cast<size_t>(row) * srcRowPitchBytes,
                    srcRowPitchBytes);
            }

            D3D12_TEXTURE_COPY_LOCATION srcLoc = {};
            srcLoc.pResource = alloc.Buffer.GetResource();
            srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            srcLoc.PlacedFootprint.Offset = alignedOffset;
            srcLoc.PlacedFootprint.Footprint = { format, boxWidthTexels, boxHeightTexels, 1u, dstRowPitch };

            D3D12_TEXTURE_COPY_LOCATION dstLoc = {};
            dstLoc.pResource = dstTexture;
            dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dstLoc.SubresourceIndex = dstSubresource;

            const D3D12_BOX srcBox = { 0u, 0u, 0u, boxWidthTexels, boxHeightTexels, 1u };
            ctx.GetCommandList()->CopyTextureRegion(&dstLoc, dstX, dstY, 0u, &srcLoc, &srcBox);
        }
    } // namespace Detail

    // -------------------------------------------------------------------------
    // Capability checks & tiling layout
    // -------------------------------------------------------------------------

    bool AreVirtualTextureTiersSupported(
        D3D12_TILED_RESOURCES_TIER tiledTier,
        D3D12_SAMPLER_FEEDBACK_TIER feedbackTier)
    {
        return (tiledTier >= D3D12_TILED_RESOURCES_TIER_2) &&
            (feedbackTier >= D3D12_SAMPLER_FEEDBACK_TIER_0_9);
    }

    bool IsSamplerAddressModeAllowedForFeedback(
        D3D12_SAMPLER_FEEDBACK_TIER feedbackTier,
        D3D12_TEXTURE_ADDRESS_MODE addressU,
        D3D12_TEXTURE_ADDRESS_MODE addressV)
    {
        if (feedbackTier < D3D12_SAMPLER_FEEDBACK_TIER_0_9 ||
            !IsValidD3D12AddressMode(addressU) || !IsValidD3D12AddressMode(addressV))
            return false;

        if (feedbackTier == D3D12_SAMPLER_FEEDBACK_TIER_0_9)
        {
            auto ok09 = [](D3D12_TEXTURE_ADDRESS_MODE m)
            {
                return m == D3D12_TEXTURE_ADDRESS_MODE_WRAP || m == D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            };
            return ok09(addressU) && ok09(addressV);
        }
        return true;
    }

    bool ComputeSamplerFeedbackMipRegion(
        uint32_t textureWidth,
        uint32_t textureHeight,
        uint32_t preferredTileWidthTexels,
        uint32_t preferredTileHeightTexels,
        D3D12_MIP_REGION& outRegion)
    {
        outRegion = {};
        if (textureWidth < 8u || textureHeight < 8u ||
            preferredTileWidthTexels == 0u || preferredTileHeightTexels == 0u)
            return false;

        uint32_t regionW = std::bit_floor(std::min(preferredTileWidthTexels, textureWidth / 2u));
        uint32_t regionH = std::bit_floor(std::min(preferredTileHeightTexels, textureHeight / 2u));
        if (regionW < 4u || regionH < 4u)
            return false;

        while (static_cast<uint64_t>(regionW) * regionH > 65536ull)
        {
            if (regionW >= regionH && regionW > 4u) regionW >>= 1u;
            else if (regionH > 4u) regionH >>= 1u;
            else return false;
        }

        outRegion = { regionW, regionH, 1u };
        return true;
    }

    bool IsVirtualTextureEligibleFormat(DXGI_FORMAT format)
    {
        return format == DXGI_FORMAT_BC6H_UF16 || format == DXGI_FORMAT_BC6H_SF16 ||
            format == DXGI_FORMAT_BC7_UNORM || format == DXGI_FORMAT_BC7_UNORM_SRGB;
    }

    uint32_t TextureTilingLayout::GetFirstResidentMip() const
    {
        if (PackedMipInfo.NumStandardMips == 0u)
            return 0u;
        return HasPackedMipTail()
            ? PackedMipInfo.NumStandardMips
            : static_cast<uint32_t>(PackedMipInfo.NumStandardMips) - 1u;
    }

    uint32_t TextureTilingLayout::GetStreamableMipCount() const { return GetFirstResidentMip(); }

    uint32_t TextureTilingLayout::GetResidentTileCount() const
    {
        if (HasPackedMipTail())
            return PackedMipInfo.NumTilesForPackedMips;
        if (PackedMipInfo.NumStandardMips == 0u)
            return 0u;
        const uint32_t coarsestMip = static_cast<uint32_t>(PackedMipInfo.NumStandardMips) - 1u;
        if (coarsestMip >= SubresourceTilings.size())
            return 0u;
        const D3D12_SUBRESOURCE_TILING& sub = SubresourceTilings[coarsestMip];
        return static_cast<uint32_t>(sub.WidthInTiles) * sub.HeightInTiles * sub.DepthInTiles;
    }

    bool TextureTilingLayout::IsStreamable() const
    {
        const uint32_t streamableMips = GetStreamableMipCount();
        return streamableMips > 0u && TextureWidth > 0u && TextureHeight > 0u &&
            StandardTileShape.WidthInTexels > 0u && StandardTileShape.HeightInTexels > 0u &&
            SubresourceTilings.size() >= streamableMips;
    }

    bool QueryResourceTilingLayout(
        ID3D12Device* device,
        ID3D12Resource* resource,
        TextureTilingLayout& outLayout)
    {
        outLayout = {};
        if (device == nullptr || resource == nullptr)
            return false;

        const D3D12_RESOURCE_DESC desc = resource->GetDesc();
        if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
            desc.Width == 0u || desc.Height == 0u || desc.MipLevels == 0u || desc.DepthOrArraySize != 1u)
            return false;

        outLayout.TextureWidth = static_cast<uint32_t>(desc.Width);
        outLayout.TextureHeight = desc.Height;
        outLayout.MipCount = desc.MipLevels;

        UINT numSubresourceTilings = desc.MipLevels;
        outLayout.SubresourceTilings.resize(numSubresourceTilings);
        device->GetResourceTiling(
            resource, &outLayout.NumTilesForEntireResource, &outLayout.PackedMipInfo,
            &outLayout.StandardTileShape, &numSubresourceTilings, 0u, outLayout.SubresourceTilings.data());
        outLayout.SubresourceTilings.resize(numSubresourceTilings);

        return outLayout.StandardTileShape.WidthInTexels > 0u && outLayout.StandardTileShape.HeightInTexels > 0u;
    }

    FeedbackGridDesc ComputeFeedbackGridDesc(
        uint32_t textureWidth,
        uint32_t textureHeight,
        uint32_t regionWidthTexels,
        uint32_t regionHeightTexels)
    {
        if (textureWidth == 0u || textureHeight == 0u || regionWidthTexels == 0u || regionHeightTexels == 0u)
            return {};
        return FeedbackGridDesc{
            regionWidthTexels, regionHeightTexels,
            (textureWidth + regionWidthTexels - 1u) / regionWidthTexels,
            (textureHeight + regionHeightTexels - 1u) / regionHeightTexels
        };
    }

    // -------------------------------------------------------------------------
    // SparseTexture lifecycle, descriptors, creation & tile operations
    // -------------------------------------------------------------------------

    void SparseTexture::Destroy()
    {
        GpuResource::Destroy();
        m_MinMipTexture.Destroy();
        m_ResidentTailHeap.Reset();
        m_FeedbackResource.Reset();
        m_FeedbackState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        for (uint32_t i = 0u; i < kFeedbackReadbackSlotCount; ++i)
        {
            m_FeedbackReadbackBuffers[i].Reset();
            m_FeedbackReadbackStates[i] = D3D12_RESOURCE_STATE_COMMON;
        }
        m_SrvHandle.ptr = D3D12_GPU_VIRTUAL_ADDRESS_UNKNOWN;
        m_FeedbackClearUavCpu.ptr = D3D12_GPU_VIRTUAL_ADDRESS_UNKNOWN;
        m_FeedbackUavShaderVisible = DescriptorHandle();
        m_FeedbackDescriptorIndex = MATERIAL_INVALID_DESCRIPTOR_INDEX;
        m_MinMipDescriptorIndex = MATERIAL_INVALID_DESCRIPTOR_INDEX;
        m_FeedbackMipRegion = {};
        m_FeedbackGrid = {};
        m_Tiling = {};
        m_SourceDesc = {};
        m_GpuFormat = DXGI_FORMAT_UNKNOWN;
        m_GpuWidth = m_GpuHeight = m_GpuMipCount = m_StartMip = m_ResidentTailTileCount = 0u;
        m_IsSparse = false;
    }

    uint32_t SparseTexture::GetReadbackBufferCount() const
    {
        uint32_t count = 0u;
        for (const auto& buf : m_FeedbackReadbackBuffers)
            if (buf != nullptr) ++count;
        return count;
    }

    bool SparseTexture::BindFeedbackDescriptor(
        ID3D12Device* device,
        DescriptorHandle shaderVisibleHandle,
        uint32_t descriptorIndex)
    {
        if (device == nullptr || !HasFeedback() || !shaderVisibleHandle.IsShaderVisible())
            return false;
        Microsoft::WRL::ComPtr<ID3D12Device8> device8;
        if (FAILED(device->QueryInterface(MY_IID_PPV_ARGS(&device8))))
            return false;

        device8->CreateSamplerFeedbackUnorderedAccessView(GetResource(), m_FeedbackResource.Get(), shaderVisibleHandle);
        m_FeedbackUavShaderVisible = shaderVisibleHandle;
        m_FeedbackDescriptorIndex = descriptorIndex;
        return true;
    }

    bool SparseTexture::BindMinMipDescriptor(
        ID3D12Device* device,
        DescriptorHandle shaderVisibleHandle,
        uint32_t descriptorIndex)
    {
        if (device == nullptr || !HasMinMip() || !shaderVisibleHandle.IsShaderVisible())
            return false;

        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
        srvDesc.Format = DXGI_FORMAT_R8_UINT;
        srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Texture2D.MipLevels = 1u;
        device->CreateShaderResourceView(m_MinMipTexture.GetResource(), &srvDesc, shaderVisibleHandle);
        m_MinMipDescriptorIndex = descriptorIndex;
        return true;
    }

    void PopulateMaterialBindingVirtualTexture(
        Renderer::MaterialTextureBinding& binding,
        const SparseTexture& texture,
        D3D12_TEXTURE_ADDRESS_MODE addressU,
        D3D12_TEXTURE_ADDRESS_MODE addressV)
    {
        if (!texture.HasFeedback() || texture.GetFeedbackDescriptorIndex() == MATERIAL_INVALID_DESCRIPTOR_INDEX)
            return;

        const D3D12_MIP_REGION& region = texture.GetFeedbackMipRegion();
        const uint32_t regWLog2 = (region.Width > 0u) ? static_cast<uint32_t>(std::countr_zero(region.Width)) : 2u;
        const uint32_t regHLog2 = (region.Height > 0u) ? static_cast<uint32_t>(std::countr_zero(region.Height)) : 2u;

        binding.Flags &= ~(
            MATERIAL_BINDING_FLAG_CLAMP_U | MATERIAL_BINDING_FLAG_CLAMP_V |
            (MATERIAL_BINDING_REGION_LOG2_MASK << MATERIAL_BINDING_REGION_W_LOG2_SHIFT) |
            (MATERIAL_BINDING_REGION_LOG2_MASK << MATERIAL_BINDING_REGION_H_LOG2_SHIFT));
        binding.Flags |= MATERIAL_BINDING_FLAG_VIRTUAL_TEXTURE |
            ((addressU == D3D12_TEXTURE_ADDRESS_MODE_CLAMP) ? MATERIAL_BINDING_FLAG_CLAMP_U : 0u) |
            ((addressV == D3D12_TEXTURE_ADDRESS_MODE_CLAMP) ? MATERIAL_BINDING_FLAG_CLAMP_V : 0u) |
            ((regWLog2 & MATERIAL_BINDING_REGION_LOG2_MASK) << MATERIAL_BINDING_REGION_W_LOG2_SHIFT) |
            ((regHLog2 & MATERIAL_BINDING_REGION_LOG2_MASK) << MATERIAL_BINDING_REGION_H_LOG2_SHIFT);

        binding.FeedbackDescriptorIndex = texture.GetFeedbackDescriptorIndex();
        binding.MinMipDescriptorIndex = texture.GetMinMipDescriptorIndex();
        binding.UvOffsetAndReserved[2] = static_cast<float>(texture.GetTilingLayout().GetFirstResidentMip());
    }

    HRESULT CreateSparseTextureFromNyxVt(
        ID3D12Device* device,
        ID3D12CommandQueue* commandQueue,
        const Graphics::NyxVtContainer& container,
        uint32_t textureId,
        const SparseTextureCreateOptions& options,
        D3D12_CPU_DESCRIPTOR_HANDLE srvHandle,
        SparseTexture& outTexture,
        std::string* outError)
    {
        outTexture.Destroy();
        if (device == nullptr || commandQueue == nullptr || !container.IsOpen())
        {
            SetError(outError, "Invalid device, command queue, or closed .nyxvt container");
            return E_INVALIDARG;
        }

        Graphics::NyxVtTextureDesc desc;
        if (!container.GetTextureDesc(textureId, desc) || !desc.IsValid())
        {
            SetError(outError, "Invalid or unused textureId in .nyxvt container");
            return E_INVALIDARG;
        }

        const DXGI_FORMAT sourceFormat = options.ForceSRGB ? Graphics::MakeNyxVtSrgbFormat(desc.Format) : desc.Format;
        const bool vtAllowed =
            options.EnableVirtualTexturing &&
            AreVirtualTextureTiersSupported(Graphics::g_TiledResourcesTier, Graphics::g_SamplerFeedbackTier) &&
            options.SamplerAddressingCompatible &&
            IsVirtualTextureEligibleFormat(sourceFormat) &&
            (((desc.Width % 4u == 0u) && (desc.Height % 4u == 0u)) || Graphics::g_bUnalignedBlockTexturesSupported);

        auto createResidentFallback = [&]() -> HRESULT
        {
            Graphics::NyxVtLoadOptions residentOpts = { options.FallbackMaxSize, options.ForceSRGB };
            Microsoft::WRL::ComPtr<ID3D12Resource> residentResource;
            Graphics::NyxVtLoadResult loadResult = {};
            const HRESULT hr = Graphics::CreateResidentTextureFromNyxVt(
                device, container, textureId, residentOpts,
                residentResource.GetAddressOf(), srvHandle, &loadResult, outError);
            if (FAILED(hr))
                return hr;

            outTexture.m_pResource = std::move(residentResource);
            outTexture.m_UsageState = D3D12_RESOURCE_STATE_GENERIC_READ;
            outTexture.m_TransitioningState = static_cast<D3D12_RESOURCE_STATES>(-1);
            outTexture.m_SrvHandle = srvHandle;
            outTexture.m_SourceDesc = desc;
            outTexture.m_GpuFormat = loadResult.GpuFormat;
            outTexture.m_GpuWidth = loadResult.GpuWidth;
            outTexture.m_GpuHeight = loadResult.GpuHeight;
            outTexture.m_GpuMipCount = loadResult.GpuMipCount;
            outTexture.m_StartMip = loadResult.StartMip;
            outTexture.m_IsSparse = false;
            return S_OK;
        };

        Microsoft::WRL::ComPtr<ID3D12Device8> device8;
        if (!vtAllowed || FAILED(device->QueryInterface(MY_IID_PPV_ARGS(&device8))))
            return createResidentFallback();

        D3D12_RESOURCE_DESC texDesc = CD3DX12_RESOURCE_DESC::Tex2D(
            sourceFormat, desc.Width, desc.Height, 1u, static_cast<UINT16>(desc.MipCount),
            1u, 0u, D3D12_RESOURCE_FLAG_NONE, D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE);
        Microsoft::WRL::ComPtr<ID3D12Resource> reservedResource;
        HRESULT hr = device->CreateReservedResource(
            &texDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, MY_IID_PPV_ARGS(&reservedResource));
        if (FAILED(hr))
        {
            SetError(outError, "CreateReservedResource failed for .nyxvt sparse texture");
            return hr;
        }

        TextureTilingLayout tiling;
        if (!QueryResourceTilingLayout(device, reservedResource.Get(), tiling))
        {
            SetError(outError, "GetResourceTiling returned invalid layout");
            return E_FAIL;
        }
        if (tiling.PackedMipInfo.NumStandardMips == 0u || !tiling.IsStreamable())
            return createResidentFallback();

        D3D12_MIP_REGION feedbackRegion = {};
        if (!ComputeSamplerFeedbackMipRegion(
            desc.Width, desc.Height,
            tiling.StandardTileShape.WidthInTexels, tiling.StandardTileShape.HeightInTexels,
            feedbackRegion))
            return createResidentFallback();

        const FeedbackGridDesc feedbackGrid = ComputeFeedbackGridDesc(
            desc.Width, desc.Height, feedbackRegion.Width, feedbackRegion.Height);
        const UINT64 decodedBytes = static_cast<UINT64>(feedbackGrid.GridWidth) * feedbackGrid.GridHeight;
        if (decodedBytes == 0ull)
            return createResidentFallback();

        const D3D12_HEAP_PROPERTIES defaultHeapProps = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);

        D3D12_RESOURCE_DESC1 feedbackDesc = {};
        feedbackDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        feedbackDesc.Width = desc.Width;
        feedbackDesc.Height = desc.Height;
        feedbackDesc.DepthOrArraySize = 1;
        feedbackDesc.MipLevels = static_cast<UINT16>(desc.MipCount);
        feedbackDesc.Format = DXGI_FORMAT_SAMPLER_FEEDBACK_MIN_MIP_OPAQUE;
        feedbackDesc.SampleDesc.Count = 1;
        feedbackDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        feedbackDesc.SamplerFeedbackMipRegion = feedbackRegion;
        Microsoft::WRL::ComPtr<ID3D12Resource> feedbackResource;
        if (FAILED(device8->CreateCommittedResource2(
            &defaultHeapProps, D3D12_HEAP_FLAG_NONE, &feedbackDesc,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, nullptr, MY_IID_PPV_ARGS(&feedbackResource))))
            return createResidentFallback();

        const D3D12_RESOURCE_DESC minMipDesc = CD3DX12_RESOURCE_DESC::Tex2D(
            DXGI_FORMAT_R8_UINT, feedbackGrid.GridWidth, feedbackGrid.GridHeight, 1u, 1u);
        Microsoft::WRL::ComPtr<ID3D12Resource> minMipResource;
        if (FAILED(device->CreateCommittedResource(
            &defaultHeapProps, D3D12_HEAP_FLAG_NONE, &minMipDesc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, MY_IID_PPV_ARGS(&minMipResource))))
            return createResidentFallback();

        const D3D12_HEAP_PROPERTIES readbackHeapProps = device->GetCustomHeapProperties(0u, D3D12_HEAP_TYPE_READBACK);
        const D3D12_RESOURCE_DESC readbackBufDesc = CD3DX12_RESOURCE_DESC::Buffer(decodedBytes);
        Microsoft::WRL::ComPtr<ID3D12Resource> readbackBuffers[kFeedbackReadbackSlotCount];
        for (uint32_t slot = 0u; slot < kFeedbackReadbackSlotCount; ++slot)
        {
            if (FAILED(device->CreateCommittedResource(
                &readbackHeapProps, D3D12_HEAP_FLAG_NONE, &readbackBufDesc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, MY_IID_PPV_ARGS(&readbackBuffers[slot]))))
                return createResidentFallback();
        }

        const uint32_t firstResidentMip = tiling.GetFirstResidentMip();
        const uint32_t residentTileCount = tiling.GetResidentTileCount();
        if (residentTileCount == 0u || firstResidentMip >= desc.MipCount)
        {
            SetError(outError, "Invalid resident tail tile count from GetResourceTiling");
            return E_FAIL;
        }

        Microsoft::WRL::ComPtr<ID3D12Heap> residentTailHeap;
        hr = Detail::CreateDefaultTextureTileHeap(device, residentTileCount, residentTailHeap);
        if (FAILED(hr))
        {
            SetError(outError, "CreateHeap failed for sparse texture resident tail heap");
            return hr;
        }

        D3D12_TILED_RESOURCE_COORDINATE tailCoord = { 0u, 0u, 0u, tiling.HasPackedMipTail() ? tiling.PackedMipInfo.NumStandardMips : firstResidentMip };
        D3D12_TILE_REGION_SIZE tailRegion = {};
        tailRegion.NumTiles = residentTileCount;
        if (!tiling.HasPackedMipTail())
        {
            const D3D12_SUBRESOURCE_TILING& sub = tiling.SubresourceTilings[firstResidentMip];
            tailRegion = { residentTileCount, TRUE, sub.WidthInTiles, sub.HeightInTiles, sub.DepthInTiles };
        }
        const D3D12_TILE_RANGE_FLAGS rangeFlag = D3D12_TILE_RANGE_FLAG_NONE;
        const UINT heapOffset = 0u;
        commandQueue->UpdateTileMappings(
            reservedResource.Get(), 1u, &tailCoord, &tailRegion,
            residentTailHeap.Get(), 1u, &rangeFlag, &heapOffset, &residentTileCount, D3D12_TILE_MAPPING_FLAG_NONE);

        std::vector<uint8_t> tailBuffer;
        if (desc.FirstTailMip < desc.MipCount && !container.ReadTail(textureId, tailBuffer, outError))
            return E_FAIL;

        outTexture.m_pResource = std::move(reservedResource);
        outTexture.m_UsageState = D3D12_RESOURCE_STATE_COPY_DEST;
        outTexture.m_TransitioningState = static_cast<D3D12_RESOURCE_STATES>(-1);
        outTexture.m_MinMipTexture = GpuResource(minMipResource.Get(), D3D12_RESOURCE_STATE_COPY_DEST);

        CommandContext& ctx = CommandContext::Begin(L"Upload NyxVt Sparse Resident Tail");
        std::vector<uint8_t> tileBuffer;
        bool uploadOk = true;

        for (uint32_t mip = firstResidentMip; mip < desc.MipCount && uploadOk; ++mip)
        {
            if (mip < desc.FirstTailMip)
            {
                Graphics::NyxVtMipDesc mipDesc;
                if (!container.GetMipDesc(textureId, mip, mipDesc))
                {
                    SetError(outError, "Failed to query disk mip metadata for driver-packed fine mip");
                    uploadOk = false;
                    break;
                }
                for (uint32_t ty = 0u; ty < mipDesc.TilesY && uploadOk; ++ty)
                {
                    for (uint32_t tx = 0u; tx < mipDesc.TilesX && uploadOk; ++tx)
                    {
                        Graphics::NyxVtTileInfo tileInfo;
                        if (!container.GetTileInfo(textureId, mip, tx, ty, tileInfo) ||
                            !container.ReadTile(textureId, mip, tx, ty, tileBuffer, outError))
                        {
                            uploadOk = false;
                            break;
                        }
                        uploadOk = UploadTilePayloadForMip(
                            ctx, outTexture.GetResource(), sourceFormat, desc, mip,
                            tileInfo.OriginX, tileInfo.OriginY, desc.TileWidthTexels, desc.TileHeightTexels,
                            tileBuffer.data(), tileBuffer.size(), outError);
                    }
                }
            }
            else
            {
                uint64_t offsetInTail = 0;
                uint32_t srcRowPitch = 0, rowCount = 0, mipBytes = 0;
                if (!Graphics::ComputeNyxVtTailMipLayout(desc, mip, offsetInTail, srcRowPitch, rowCount, mipBytes) ||
                    offsetInTail + mipBytes > tailBuffer.size())
                {
                    SetError(outError, "Disk tail mip layout out of range while uploading sparse resident tail");
                    uploadOk = false;
                    break;
                }
                const UINT boxW = Graphics::ComputeNyxVtBlockCount(Graphics::ComputeNyxVtMipExtent(desc.Width, mip), desc.BlockWidthTexels) * desc.BlockWidthTexels;
                const UINT boxH = Graphics::ComputeNyxVtBlockCount(Graphics::ComputeNyxVtMipExtent(desc.Height, mip), desc.BlockHeightTexels) * desc.BlockHeightTexels;
                Detail::StageAndCopyTextureRegion(
                    ctx, outTexture.GetResource(), mip, 0u, 0u, sourceFormat,
                    boxW, boxH, tailBuffer.data() + offsetInTail, srcRowPitch, rowCount);
            }
        }

        const std::vector<uint8_t> initialMinMip(
            static_cast<size_t>(feedbackGrid.GridWidth) * feedbackGrid.GridHeight,
            static_cast<uint8_t>(std::min<uint32_t>(firstResidentMip, 255u)));
        Detail::StageAndCopyTextureRegion(
            ctx, minMipResource.Get(), 0u, 0u, 0u, DXGI_FORMAT_R8_UINT,
            feedbackGrid.GridWidth, feedbackGrid.GridHeight,
            initialMinMip.data(), feedbackGrid.GridWidth, feedbackGrid.GridHeight);

        ctx.TransitionResource(outTexture, D3D12_RESOURCE_STATE_GENERIC_READ);
        ctx.TransitionResource(outTexture.m_MinMipTexture, D3D12_RESOURCE_STATE_GENERIC_READ);
        ctx.Finish(true);

        if (!uploadOk)
        {
            outTexture.Destroy();
            return E_FAIL;
        }

        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
        srvDesc.Format = sourceFormat;
        srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Texture2D.MipLevels = desc.MipCount;
        device->CreateShaderResourceView(outTexture.GetResource(), &srvDesc, srvHandle);

        const D3D12_CPU_DESCRIPTOR_HANDLE clearUavCpu = Graphics::AllocateDescriptor(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        device8->CreateSamplerFeedbackUnorderedAccessView(outTexture.GetResource(), feedbackResource.Get(), clearUavCpu);

        const std::wstring debugName = container.GetFilePath() + L"#vt_sparse_tex" + std::to_wstring(textureId);
        outTexture.GetResource()->SetName(debugName.c_str());
        residentTailHeap->SetName((debugName + L"_ResidentTailHeap").c_str());
        feedbackResource->SetName((debugName + L"_FeedbackMinMip").c_str());
        minMipResource->SetName((debugName + L"_ResidencyMinMip").c_str());
        for (uint32_t slot = 0u; slot < kFeedbackReadbackSlotCount; ++slot)
        {
            readbackBuffers[slot]->SetName((debugName + L"_FeedbackReadback_" + std::to_wstring(slot)).c_str());
            outTexture.m_FeedbackReadbackBuffers[slot] = std::move(readbackBuffers[slot]);
            outTexture.m_FeedbackReadbackStates[slot] = D3D12_RESOURCE_STATE_COMMON;
        }

        outTexture.m_ResidentTailHeap = std::move(residentTailHeap);
        outTexture.m_FeedbackResource = std::move(feedbackResource);
        outTexture.m_FeedbackState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        outTexture.m_SrvHandle = srvHandle;
        outTexture.m_FeedbackClearUavCpu = clearUavCpu;
        outTexture.m_FeedbackMipRegion = feedbackRegion;
        outTexture.m_FeedbackGrid = feedbackGrid;
        outTexture.m_Tiling = std::move(tiling);
        outTexture.m_SourceDesc = desc;
        outTexture.m_GpuFormat = sourceFormat;
        outTexture.m_GpuWidth = desc.Width;
        outTexture.m_GpuHeight = desc.Height;
        outTexture.m_GpuMipCount = desc.MipCount;
        outTexture.m_StartMip = 0u;
        outTexture.m_ResidentTailTileCount = residentTileCount;
        outTexture.m_IsSparse = true;
        return S_OK;
    }

    bool MapStandardTile(
        ID3D12CommandQueue* commandQueue,
        const SparseTexture& texture,
        uint32_t mip,
        uint32_t tileX,
        uint32_t tileY,
        ID3D12Heap* physicalHeap,
        uint32_t heapTileOffset,
        std::string* outError)
    {
        if (commandQueue == nullptr || physicalHeap == nullptr)
        {
            SetError(outError, "Invalid commandQueue or physicalHeap for MapStandardTile");
            return false;
        }
        if (!ValidateStreamableTileCoord(texture, mip, tileX, tileY, outError))
            return false;

        const D3D12_TILED_RESOURCE_COORDINATE coord = { tileX, tileY, 0u, mip };
        const D3D12_TILE_REGION_SIZE region = { 1u, TRUE, 1u, 1u, 1u };
        const D3D12_TILE_RANGE_FLAGS flag = D3D12_TILE_RANGE_FLAG_NONE;
        const UINT count = 1u;
        commandQueue->UpdateTileMappings(
            const_cast<ID3D12Resource*>(texture.GetResource()),
            1u, &coord, &region, physicalHeap, 1u, &flag, &heapTileOffset, &count, D3D12_TILE_MAPPING_FLAG_NONE);
        return true;
    }

    bool UnmapStandardTile(
        ID3D12CommandQueue* commandQueue,
        const SparseTexture& texture,
        uint32_t mip,
        uint32_t tileX,
        uint32_t tileY,
        std::string* outError)
    {
        if (commandQueue == nullptr)
        {
            SetError(outError, "Invalid commandQueue for UnmapStandardTile");
            return false;
        }
        if (!ValidateStreamableTileCoord(texture, mip, tileX, tileY, outError))
            return false;

        const D3D12_TILED_RESOURCE_COORDINATE coord = { tileX, tileY, 0u, mip };
        const D3D12_TILE_REGION_SIZE region = { 1u, TRUE, 1u, 1u, 1u };
        const D3D12_TILE_RANGE_FLAGS flag = D3D12_TILE_RANGE_FLAG_NULL;
        const UINT count = 1u;
        commandQueue->UpdateTileMappings(
            const_cast<ID3D12Resource*>(texture.GetResource()),
            1u, &coord, &region, nullptr, 1u, &flag, nullptr, &count, D3D12_TILE_MAPPING_FLAG_NONE);
        return true;
    }

    bool UploadStandardTile(
        CommandContext& ctx,
        const SparseTexture& texture,
        uint32_t mip,
        uint32_t tileX,
        uint32_t tileY,
        const uint8_t* tileData,
        size_t tileDataSize,
        std::string* outError)
    {
        if (!ValidateStreamableTileCoord(texture, mip, tileX, tileY, outError))
            return false;

        const D3D12_TILE_SHAPE& shape = texture.GetTilingLayout().StandardTileShape;
        return UploadTilePayloadForMip(
            ctx, const_cast<ID3D12Resource*>(texture.GetResource()),
            texture.GetGpuFormat(), texture.GetSourceDesc(), mip,
            tileX * shape.WidthInTexels, tileY * shape.HeightInTexels,
            shape.WidthInTexels, shape.HeightInTexels, tileData, tileDataSize, outError);
    }
}
