#include "TextureStreaming.h"

#include "../Core/CommandContext.h"
#include "../Core/GraphicsCore.h"
#include "../Core/Math/Common.h"
#include "../Core/NyxVtLoader.h"

#include <algorithm>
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

        void StageAndCopyBcRegion(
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
            const UINT dstRowPitch = static_cast<UINT>(
                Math::AlignUp(static_cast<size_t>(srcRowPitchBytes), D3D12_TEXTURE_DATA_PITCH_ALIGNMENT));
            const size_t copyBytes = static_cast<size_t>(dstRowPitch) * rowCount;

            DynAlloc alloc = ctx.ReserveUploadMemory(copyBytes + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
            const size_t alignedOffset = Math::AlignUp(alloc.Offset, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
            const size_t offsetDelta = alignedOffset - alloc.Offset;
            uint8_t* dstBase = static_cast<uint8_t*>(alloc.DataPtr) + offsetDelta;

            for (UINT row = 0; row < rowCount; ++row)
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
            srcLoc.PlacedFootprint.Footprint.Format = format;
            srcLoc.PlacedFootprint.Footprint.Width = boxWidthTexels;
            srcLoc.PlacedFootprint.Footprint.Height = boxHeightTexels;
            srcLoc.PlacedFootprint.Footprint.Depth = 1;
            srcLoc.PlacedFootprint.Footprint.RowPitch = dstRowPitch;

            D3D12_TEXTURE_COPY_LOCATION dstLoc = {};
            dstLoc.pResource = dstTexture;
            dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dstLoc.SubresourceIndex = dstSubresource;

            D3D12_BOX srcBox = {};
            srcBox.left = 0;
            srcBox.top = 0;
            srcBox.front = 0;
            srcBox.right = boxWidthTexels;
            srcBox.bottom = boxHeightTexels;
            srcBox.back = 1;

            ctx.GetCommandList()->CopyTextureRegion(&dstLoc, dstX, dstY, 0, &srcLoc, &srcBox);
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
            const uint32_t firstResidentMip = tiling.GetFirstResidentMip();
            if (mip >= firstResidentMip || mip >= tiling.SubresourceTilings.size())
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

            const uint32_t validW = std::min(tileWidthTexels, mipW - originX);
            const uint32_t validH = std::min(tileHeightTexels, mipH - originY);
            const uint32_t blocksW = Graphics::ComputeNyxVtBlockCount(validW, sourceDesc.BlockWidthTexels);
            const uint32_t blocksH = Graphics::ComputeNyxVtBlockCount(validH, sourceDesc.BlockHeightTexels);
            const uint32_t srcRowPitch = blocksW * sourceDesc.BytesPerBlock;
            const size_t requiredBytes = static_cast<size_t>(srcRowPitch) * blocksH;

            if (tileData == nullptr || tileDataSize < requiredBytes)
            {
                SetError(outError, "Tile buffer is null or smaller than required BC block payload");
                return false;
            }

            const UINT boxW = blocksW * sourceDesc.BlockWidthTexels;
            const UINT boxH = blocksH * sourceDesc.BlockHeightTexels;

            StageAndCopyBcRegion(
                ctx,
                dstResource,
                static_cast<UINT>(mip),
                static_cast<UINT>(originX),
                static_cast<UINT>(originY),
                gpuFormat,
                boxW,
                boxH,
                tileData,
                static_cast<UINT>(srcRowPitch),
                static_cast<UINT>(blocksH));
            return true;
        }
    } // namespace

    uint32_t TextureTilingLayout::GetFirstResidentMip() const
    {
        if (PackedMipInfo.NumStandardMips == 0u)
            return 0u;
        if (HasPackedMipTail())
            return PackedMipInfo.NumStandardMips;
        return static_cast<uint32_t>(PackedMipInfo.NumStandardMips) - 1u;
    }

    uint32_t TextureTilingLayout::GetStreamableMipCount() const
    {
        return GetFirstResidentMip();
    }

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
        return static_cast<uint32_t>(sub.WidthInTiles) *
            static_cast<uint32_t>(sub.HeightInTiles) *
            static_cast<uint32_t>(sub.DepthInTiles);
    }

    bool TextureTilingLayout::IsStreamable() const
    {
        const uint32_t streamableMips = GetStreamableMipCount();
        return streamableMips > 0u &&
            TextureWidth > 0u &&
            TextureHeight > 0u &&
            StandardTileShape.WidthInTexels > 0u &&
            StandardTileShape.HeightInTexels > 0u &&
            SubresourceTilings.size() >= streamableMips;
    }

    void SparseTexture::Destroy()
    {
        GpuResource::Destroy();
        m_ResidentTailHeap.Reset();
        m_SrvHandle.ptr = D3D12_GPU_VIRTUAL_ADDRESS_UNKNOWN;
        m_Tiling = {};
        m_SourceDesc = {};
        m_GpuFormat = DXGI_FORMAT_UNKNOWN;
        m_GpuWidth = 0;
        m_GpuHeight = 0;
        m_GpuMipCount = 0;
        m_StartMip = 0;
        m_ResidentTailTileCount = 0;
        m_IsSparse = false;
    }

    bool IsVirtualTextureEligibleFormat(DXGI_FORMAT format)
    {
        switch (format)
        {
        case DXGI_FORMAT_BC6H_UF16:
        case DXGI_FORMAT_BC6H_SF16:
        case DXGI_FORMAT_BC7_UNORM:
        case DXGI_FORMAT_BC7_UNORM_SRGB:
            return true;
        default:
            return false;
        }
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
            desc.Width == 0u ||
            desc.Height == 0u ||
            desc.MipLevels == 0u ||
            desc.DepthOrArraySize != 1u)
        {
            return false;
        }

        outLayout.TextureWidth = static_cast<uint32_t>(desc.Width);
        outLayout.TextureHeight = desc.Height;
        outLayout.MipCount = desc.MipLevels;

        UINT numSubresourceTilings = desc.MipLevels;
        outLayout.SubresourceTilings.resize(numSubresourceTilings);
        device->GetResourceTiling(
            resource,
            &outLayout.NumTilesForEntireResource,
            &outLayout.PackedMipInfo,
            &outLayout.StandardTileShape,
            &numSubresourceTilings,
            0u,
            outLayout.SubresourceTilings.data());
        outLayout.SubresourceTilings.resize(numSubresourceTilings);

        return outLayout.StandardTileShape.WidthInTexels > 0u &&
            outLayout.StandardTileShape.HeightInTexels > 0u;
    }

    FeedbackGridDesc ComputeFeedbackGridDesc(
        uint32_t textureWidth,
        uint32_t textureHeight,
        uint32_t regionWidthTexels,
        uint32_t regionHeightTexels)
    {
        FeedbackGridDesc grid = {};
        if (textureWidth == 0u || textureHeight == 0u || regionWidthTexels == 0u || regionHeightTexels == 0u)
            return grid;

        grid.RegionWidthTexels = regionWidthTexels;
        grid.RegionHeightTexels = regionHeightTexels;
        grid.GridWidth = (textureWidth + regionWidthTexels - 1u) / regionWidthTexels;
        grid.GridHeight = (textureHeight + regionHeightTexels - 1u) / regionHeightTexels;
        return grid;
    }

    void ResolveMinMipPageRequests(
        const TextureTilingLayout& tiling,
        uint32_t regionWidthTexels,
        uint32_t regionHeightTexels,
        const uint8_t* minMipFeedbackData,
        size_t minMipFeedbackSize,
        std::vector<VirtualTileCoord>& outRequests,
        uint32_t feedbackRowPitchBytes)
    {
        outRequests.clear();

        if (minMipFeedbackData == nullptr || !tiling.IsStreamable())
            return;

        const FeedbackGridDesc grid = ComputeFeedbackGridDesc(
            tiling.TextureWidth,
            tiling.TextureHeight,
            regionWidthTexels,
            regionHeightTexels);
        if (grid.GridWidth == 0u || grid.GridHeight == 0u)
            return;

        const uint32_t rowPitch = (feedbackRowPitchBytes == 0u) ? grid.GridWidth : feedbackRowPitchBytes;
        if (rowPitch < grid.GridWidth)
            return;

        const size_t requiredFeedbackBytes =
            static_cast<size_t>(grid.GridHeight - 1u) * rowPitch + grid.GridWidth;
        if (minMipFeedbackSize < requiredFeedbackBytes)
            return;

        const uint32_t streamableMips = tiling.GetStreamableMipCount();
        const uint32_t tileW = tiling.StandardTileShape.WidthInTexels;
        const uint32_t tileH = tiling.StandardTileShape.HeightInTexels;

        std::vector<uint32_t> mipTileOffsets(streamableMips, 0u);
        uint32_t totalStreamableTiles = 0u;
        for (uint32_t mip = 0u; mip < streamableMips; ++mip)
        {
            const D3D12_SUBRESOURCE_TILING& sub = tiling.SubresourceTilings[mip];
            if (sub.WidthInTiles == 0u || sub.HeightInTiles == 0u)
                return;
            mipTileOffsets[mip] = totalStreamableTiles;
            totalStreamableTiles += static_cast<uint32_t>(sub.WidthInTiles) * static_cast<uint32_t>(sub.HeightInTiles);
        }

        if (totalStreamableTiles == 0u)
            return;

        std::vector<uint64_t> requestedBits((totalStreamableTiles + 63u) / 64u, 0ull);

        for (uint32_t ry = 0u; ry < grid.GridHeight; ++ry)
        {
            const uint8_t* feedbackRow = minMipFeedbackData + static_cast<size_t>(ry) * rowPitch;
            const uint32_t y0 = ry * regionHeightTexels;
            const uint32_t y1 = std::min(tiling.TextureHeight, y0 + regionHeightTexels);
            if (y0 >= y1)
                continue;

            for (uint32_t rx = 0u; rx < grid.GridWidth; ++rx)
            {
                const uint8_t minMip = feedbackRow[rx];
                if (minMip == kMinMipFeedbackUnused || minMip >= streamableMips)
                    continue;

                const uint32_t x0 = rx * regionWidthTexels;
                const uint32_t x1 = std::min(tiling.TextureWidth, x0 + regionWidthTexels);
                if (x0 >= x1)
                    continue;

                // Locate target virtual tile(s) at minMip and fill all parent tiles up to
                // (but excluding) the permanently resident mip level.
                for (uint32_t mip = minMip; mip < streamableMips; ++mip)
                {
                    const uint32_t mipW = Graphics::ComputeNyxVtMipExtent(tiling.TextureWidth, mip);
                    const uint32_t mipH = Graphics::ComputeNyxVtMipExtent(tiling.TextureHeight, mip);
                    const D3D12_SUBRESOURCE_TILING& sub = tiling.SubresourceTilings[mip];

                    const uint32_t minTexelX = static_cast<uint32_t>(
                        (static_cast<uint64_t>(x0) * mipW) / tiling.TextureWidth);
                    const uint32_t maxTexelX = static_cast<uint32_t>(
                        (static_cast<uint64_t>(x1 - 1u) * mipW) / tiling.TextureWidth);
                    const uint32_t minTexelY = static_cast<uint32_t>(
                        (static_cast<uint64_t>(y0) * mipH) / tiling.TextureHeight);
                    const uint32_t maxTexelY = static_cast<uint32_t>(
                        (static_cast<uint64_t>(y1 - 1u) * mipH) / tiling.TextureHeight);

                    const uint32_t minTileX = std::min(minTexelX / tileW, static_cast<uint32_t>(sub.WidthInTiles) - 1u);
                    const uint32_t maxTileX = std::min(maxTexelX / tileW, static_cast<uint32_t>(sub.WidthInTiles) - 1u);
                    const uint32_t minTileY = std::min(minTexelY / tileH, static_cast<uint32_t>(sub.HeightInTiles) - 1u);
                    const uint32_t maxTileY = std::min(maxTexelY / tileH, static_cast<uint32_t>(sub.HeightInTiles) - 1u);

                    const uint32_t mipBase = mipTileOffsets[mip];
                    for (uint32_t ty = minTileY; ty <= maxTileY; ++ty)
                    {
                        const uint32_t rowBase = mipBase + ty * sub.WidthInTiles;
                        for (uint32_t tx = minTileX; tx <= maxTileX; ++tx)
                        {
                            const uint32_t bitIndex = rowBase + tx;
                            requestedBits[bitIndex >> 6u] |= (1ull << (bitIndex & 63u));
                        }
                    }
                }
            }
        }

        // Emit deduplicated virtual pages coarse-to-fine so parent pages precede child pages.
        for (uint32_t mip = streamableMips; mip-- > 0u;)
        {
            const D3D12_SUBRESOURCE_TILING& sub = tiling.SubresourceTilings[mip];
            const uint32_t mipBase = mipTileOffsets[mip];
            for (uint32_t ty = 0u; ty < sub.HeightInTiles; ++ty)
            {
                const uint32_t rowBase = mipBase + ty * sub.WidthInTiles;
                for (uint32_t tx = 0u; tx < sub.WidthInTiles; ++tx)
                {
                    const uint32_t bitIndex = rowBase + tx;
                    if ((requestedBits[bitIndex >> 6u] & (1ull << (bitIndex & 63u))) != 0ull)
                    {
                        outRequests.push_back(VirtualTileCoord{ mip, tx, ty });
                    }
                }
            }
        }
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

        const DXGI_FORMAT sourceFormat = options.ForceSRGB
            ? Graphics::MakeNyxVtSrgbFormat(desc.Format)
            : desc.Format;

        const bool vtHardwareSupported = options.EnableVirtualTexturing && Graphics::g_bVirtualTexturingSupported;
        const bool eligibleFormat = IsVirtualTextureEligibleFormat(sourceFormat);
        const bool topMipAligned4 = (desc.Width % 4u == 0u) && (desc.Height % 4u == 0u);
        const bool sizeAllowsBc = topMipAligned4 || Graphics::g_bUnalignedBlockTexturesSupported;

        auto createResidentFallback = [&]() -> HRESULT
        {
            Graphics::NyxVtLoadOptions residentOpts;
            residentOpts.MaxSize = options.FallbackMaxSize;
            residentOpts.ForceSRGB = options.ForceSRGB;

            Microsoft::WRL::ComPtr<ID3D12Resource> residentResource;
            Graphics::NyxVtLoadResult loadResult = {};
            const HRESULT hr = Graphics::CreateResidentTextureFromNyxVt(
                device,
                container,
                textureId,
                residentOpts,
                residentResource.GetAddressOf(),
                srvHandle,
                &loadResult,
                outError);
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
            outTexture.m_ResidentTailTileCount = 0u;
            outTexture.m_IsSparse = false;
            return S_OK;
        };

        if (!vtHardwareSupported || !eligibleFormat || !sizeAllowsBc)
            return createResidentFallback();

        // VT sparse textures ignore textureMaxSize and always build the full mip chain from disk mip 0.
        D3D12_RESOURCE_DESC texDesc = {};
        texDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        texDesc.Alignment = 0;
        texDesc.Width = desc.Width;
        texDesc.Height = desc.Height;
        texDesc.DepthOrArraySize = 1;
        texDesc.MipLevels = static_cast<UINT16>(desc.MipCount);
        texDesc.Format = sourceFormat;
        texDesc.SampleDesc.Count = 1;
        texDesc.SampleDesc.Quality = 0;
        texDesc.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
        texDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

        Microsoft::WRL::ComPtr<ID3D12Resource> reservedResource;
        HRESULT hr = device->CreateReservedResource(
            &texDesc,
            D3D12_RESOURCE_STATE_COPY_DEST,
            nullptr,
            MY_IID_PPV_ARGS(&reservedResource));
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

        // All-packed small textures (NumStandardMips == 0) or non-streamable layouts fall back
        // to ordinary resident textures to avoid 64 KiB sparse heap fragmentation.
        if (tiling.PackedMipInfo.NumStandardMips == 0u || !tiling.IsStreamable())
            return createResidentFallback();

        const uint32_t firstResidentMip = tiling.GetFirstResidentMip();
        const uint32_t residentTileCount = tiling.GetResidentTileCount();
        if (residentTileCount == 0u || firstResidentMip >= desc.MipCount)
        {
            SetError(outError, "Invalid resident tail tile count from GetResourceTiling");
            return E_FAIL;
        }

        // Separate resident tail heap (independent from any streamable physical page pool).
        D3D12_HEAP_DESC tailHeapDesc = {};
        tailHeapDesc.SizeInBytes =
            static_cast<UINT64>(residentTileCount) * D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES;
        tailHeapDesc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
        tailHeapDesc.Properties.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
        tailHeapDesc.Properties.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
        tailHeapDesc.Properties.CreationNodeMask = 1;
        tailHeapDesc.Properties.VisibleNodeMask = 1;
        tailHeapDesc.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        tailHeapDesc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;

        Microsoft::WRL::ComPtr<ID3D12Heap> residentTailHeap;
        hr = device->CreateHeap(&tailHeapDesc, MY_IID_PPV_ARGS(&residentTailHeap));
        if (FAILED(hr))
        {
            SetError(outError, "CreateHeap failed for sparse texture resident tail heap");
            return hr;
        }

        // Map complete packed mip tail (or pin the coarsest mip when there is no packed tail).
        D3D12_TILED_RESOURCE_COORDINATE tailCoord = {};
        D3D12_TILE_REGION_SIZE tailRegionSize = {};
        if (tiling.HasPackedMipTail())
        {
            tailCoord.Subresource = tiling.PackedMipInfo.NumStandardMips;
            tailCoord.X = 0;
            tailCoord.Y = 0;
            tailCoord.Z = 0;

            tailRegionSize.NumTiles = residentTileCount;
            tailRegionSize.UseBox = FALSE;
        }
        else
        {
            const D3D12_SUBRESOURCE_TILING& coarsestSub = tiling.SubresourceTilings[firstResidentMip];
            tailCoord.Subresource = firstResidentMip;
            tailCoord.X = 0;
            tailCoord.Y = 0;
            tailCoord.Z = 0;

            tailRegionSize.NumTiles = residentTileCount;
            tailRegionSize.UseBox = TRUE;
            tailRegionSize.Width = coarsestSub.WidthInTiles;
            tailRegionSize.Height = coarsestSub.HeightInTiles;
            tailRegionSize.Depth = coarsestSub.DepthInTiles;
        }

        const D3D12_TILE_RANGE_FLAGS rangeFlag = D3D12_TILE_RANGE_FLAG_NONE;
        const UINT heapRangeStartOffset = 0u;
        const UINT rangeTileCount = residentTileCount;
        commandQueue->UpdateTileMappings(
            reservedResource.Get(),
            1u,
            &tailCoord,
            &tailRegionSize,
            residentTailHeap.Get(),
            1u,
            &rangeFlag,
            &heapRangeStartOffset,
            &rangeTileCount,
            D3D12_TILE_MAPPING_FLAG_NONE);

        // Read disk tail once if any resident mip resides in the container's tail region.
        std::vector<uint8_t> tailBuffer;
        const bool needDiskTail = (desc.FirstTailMip < desc.MipCount);
        if (needDiskTail && !container.ReadTail(textureId, tailBuffer, outError))
            return E_FAIL;

        // Upload all resident mips [firstResidentMip .. MipCount - 1]:
        // - If driver packed tail starts finer than disk tail (mip < desc.FirstTailMip),
        //   read and upload the corresponding fine tiles via ReadTile.
        // - Otherwise read from the decoded disk tail via ReadTail.
        outTexture.m_pResource = std::move(reservedResource);
        outTexture.m_UsageState = D3D12_RESOURCE_STATE_COPY_DEST;
        outTexture.m_TransitioningState = static_cast<D3D12_RESOURCE_STATES>(-1);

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
                            ctx,
                            outTexture.GetResource(),
                            sourceFormat,
                            desc,
                            mip,
                            tileInfo.OriginX,
                            tileInfo.OriginY,
                            desc.TileWidthTexels,
                            desc.TileHeightTexels,
                            tileBuffer.data(),
                            tileBuffer.size(),
                            outError);
                    }
                }
            }
            else
            {
                uint64_t offsetInTail = 0;
                uint32_t srcRowPitch = 0;
                uint32_t rowCount = 0;
                uint32_t mipBytes = 0;
                if (!Graphics::ComputeNyxVtTailMipLayout(desc, mip, offsetInTail, srcRowPitch, rowCount, mipBytes) ||
                    offsetInTail + mipBytes > tailBuffer.size())
                {
                    SetError(outError, "Disk tail mip layout out of range while uploading sparse resident tail");
                    uploadOk = false;
                    break;
                }

                const uint32_t mipW = Graphics::ComputeNyxVtMipExtent(desc.Width, mip);
                const uint32_t mipH = Graphics::ComputeNyxVtMipExtent(desc.Height, mip);
                const UINT boxW = Graphics::ComputeNyxVtBlockCount(mipW, desc.BlockWidthTexels) * desc.BlockWidthTexels;
                const UINT boxH = Graphics::ComputeNyxVtBlockCount(mipH, desc.BlockHeightTexels) * desc.BlockHeightTexels;

                StageAndCopyBcRegion(
                    ctx,
                    outTexture.GetResource(),
                    static_cast<UINT>(mip),
                    0u,
                    0u,
                    sourceFormat,
                    boxW,
                    boxH,
                    tailBuffer.data() + offsetInTail,
                    static_cast<UINT>(srcRowPitch),
                    static_cast<UINT>(rowCount));
            }
        }

        ctx.TransitionResource(outTexture, D3D12_RESOURCE_STATE_GENERIC_READ);
        ctx.Finish(true);

        if (!uploadOk)
        {
            outTexture.Destroy();
            return E_FAIL;
        }

        // Create SRV covering the full mip chain (TIER_0_9 safe: MostDetailedMip == 0, ResourceMinLODClamp == 0).
        D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
        srvDesc.Format = sourceFormat;
        srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Texture2D.MipLevels = desc.MipCount;
        srvDesc.Texture2D.MostDetailedMip = 0;
        srvDesc.Texture2D.PlaneSlice = 0;
        srvDesc.Texture2D.ResourceMinLODClamp = 0.0f;
        device->CreateShaderResourceView(outTexture.GetResource(), &srvDesc, srvHandle);

        const std::wstring debugName = container.GetFilePath() + L"#vt_sparse_tex" + std::to_wstring(textureId);
        outTexture.GetResource()->SetName(debugName.c_str());
        const std::wstring heapName = debugName + L"_ResidentTailHeap";
        residentTailHeap->SetName(heapName.c_str());

        outTexture.m_ResidentTailHeap = std::move(residentTailHeap);
        outTexture.m_SrvHandle = srvHandle;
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

        D3D12_TILED_RESOURCE_COORDINATE coord = {};
        coord.X = tileX;
        coord.Y = tileY;
        coord.Z = 0;
        coord.Subresource = mip;

        D3D12_TILE_REGION_SIZE regionSize = {};
        regionSize.NumTiles = 1;
        regionSize.UseBox = TRUE;
        regionSize.Width = 1;
        regionSize.Height = 1;
        regionSize.Depth = 1;

        const D3D12_TILE_RANGE_FLAGS rangeFlag = D3D12_TILE_RANGE_FLAG_NONE;
        const UINT rangeTileCount = 1u;
        commandQueue->UpdateTileMappings(
            const_cast<ID3D12Resource*>(texture.GetResource()),
            1u,
            &coord,
            &regionSize,
            physicalHeap,
            1u,
            &rangeFlag,
            &heapTileOffset,
            &rangeTileCount,
            D3D12_TILE_MAPPING_FLAG_NONE);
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

        D3D12_TILED_RESOURCE_COORDINATE coord = {};
        coord.X = tileX;
        coord.Y = tileY;
        coord.Z = 0;
        coord.Subresource = mip;

        D3D12_TILE_REGION_SIZE regionSize = {};
        regionSize.NumTiles = 1;
        regionSize.UseBox = TRUE;
        regionSize.Width = 1;
        regionSize.Height = 1;
        regionSize.Depth = 1;

        const D3D12_TILE_RANGE_FLAGS rangeFlag = D3D12_TILE_RANGE_FLAG_NULL;
        const UINT rangeTileCount = 1u;
        commandQueue->UpdateTileMappings(
            const_cast<ID3D12Resource*>(texture.GetResource()),
            1u,
            &coord,
            &regionSize,
            nullptr,
            1u,
            &rangeFlag,
            nullptr,
            &rangeTileCount,
            D3D12_TILE_MAPPING_FLAG_NONE);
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

        const TextureTilingLayout& tiling = texture.GetTilingLayout();
        const uint32_t tileW = tiling.StandardTileShape.WidthInTexels;
        const uint32_t tileH = tiling.StandardTileShape.HeightInTexels;
        const uint32_t originX = tileX * tileW;
        const uint32_t originY = tileY * tileH;

        return UploadTilePayloadForMip(
            ctx,
            const_cast<ID3D12Resource*>(texture.GetResource()),
            texture.GetGpuFormat(),
            texture.GetSourceDesc(),
            mip,
            originX,
            originY,
            tileW,
            tileH,
            tileData,
            tileDataSize,
            outError);
    }
}
